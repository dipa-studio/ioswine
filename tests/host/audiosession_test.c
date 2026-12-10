/*
 * audiosession_test.c: host test for the in-process
 * com.apple.audio.AudioSession service (task 083).
 *
 * The requests are built the way 23G90 Foundation's NSXPCEncoder
 * writes them (bplist17: [selector, method type, [args]], NSString
 * objects as UTF-16, NSDictionary as {$class, NS.keys, NS.objects},
 * the reply block as null, repeated strings as 0x8N references) and
 * wrapped in the NSXPC XPC dictionary ("f", "proxynum", "replysig",
 * "root", "sequence"). Replies are decoded with an independent reader
 * that checks the container end offsets, the echoed reply block type
 * and every reply argument.
 *
 * Covered: registration and the IOSWINE_AUDIOSESSION=0 switch, primary
 * session creation and reuse, extra sessions, setCategory/mode batches
 * (MX and AVAS spellings, invalid values rejected atomically with an
 * NSError in NSOSStatusErrorDomain), setActive true/false, unknown
 * sessions ('!ses'), route properties (maximum/current output channels
 * 2, sample rate 48000, IO buffer 256 frames / 5.33 ms, volume 1.0),
 * preferred sample rate / IO buffer duration / output channels round
 * trips and their range checks, getProperties dictionaries, generic
 * replies for other selectors, fallback reply types, exact reply
 * bytes, malformed input, tracing and a mutation fuzz pass.
 *
 * Build (tools/host_tests.sh does this with host-shim/linux.h):
 *   cc -std=gnu11 -O1 -g -iquote <src copy> -iquote tests/host \
 *      tests/host/audiosession_test.c <src>/audiosession.c <src>/xpcwire.c
 *
 * No em dashes are used in this file.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <sys/wait.h>
#include "audiosession.h"
#include "svchost.h"
#include "xpcwire.h"

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond, ...) do { \
    g_checks++; \
    if (!(cond)) { \
        g_failures++; \
        fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
        fprintf(stderr, __VA_ARGS__); \
        fprintf(stderr, "\n"); \
    } \
} while (0)

/* ------------------------------------------------------------------ */
/* Stubs for the lsk symbols audiosession.c uses.                      */
/* ------------------------------------------------------------------ */

const char *lsk_getenv(const char *name) {
    return getenv(name);
}

static int g_reg_calls = 0;
static char g_reg_name[128];
static svchost_handler_t g_reg_handler = NULL;
static int g_reg_rc = 0;

int svchost_register(const char *name, svchost_handler_t handler, void *ctx,
                     mach_port_name_t *out_port) {
    (void)ctx;
    g_reg_calls++;
    snprintf(g_reg_name, sizeof(g_reg_name), "%s", name);
    g_reg_handler = handler;
    if (out_port != NULL) *out_port = 0x1234;
    return g_reg_rc;
}

/* ------------------------------------------------------------------ */
/* Test-side bplist17 writer (mirrors NSXPCEncoder).                   */
/* ------------------------------------------------------------------ */

typedef struct {
    uint8_t b[8192];
    uint32_t len;
    uint32_t st[16];
    int d;
} tw;

static void tw_u8(tw *w, uint8_t v) {
    if (w->len < sizeof(w->b)) w->b[w->len++] = v;
}

static void tw_le(tw *w, uint64_t v, int n) {
    for (int i = 0; i < n; i++) tw_u8(w, (uint8_t)(v >> (8 * i)));
}

static void tw_init(tw *w) {
    memcpy(w->b, "bplist17", 8);
    w->len = 8;
    w->d = 0;
}

static int tw_width(uint64_t v) {
    return v < 0x100u ? 1 : v < 0x10000u ? 2 : v <= 0xffffffffu ? 4 : 8;
}

static uint32_t tw_int(tw *w, uint64_t v) {
    uint32_t at = w->len;
    int n = tw_width(v);
    tw_u8(w, (uint8_t)(0x10 | n));
    tw_le(w, v, n);
    return at;
}

static void tw_dbl(tw *w, double d) {
    uint64_t bits;
    memcpy(&bits, &d, 8);
    tw_u8(w, 0x23);
    tw_le(w, bits, 8);
}

static void tw_flt(tw *w, float f) {
    uint32_t bits;
    memcpy(&bits, &f, 4);
    tw_u8(w, 0x22);
    tw_le(w, bits, 4);
}

static void tw_bool(tw *w, int b) { tw_u8(w, b ? 0xb0 : 0xc0); }
static void tw_null(tw *w) { tw_u8(w, 0xe0); }

static void tw_lenmark(tw *w, uint8_t t, uint32_t n) {
    if (n < 15) {
        tw_u8(w, (uint8_t)(t | n));
    } else {
        tw_u8(w, (uint8_t)(t | 0x0f));
        tw_int(w, n);
    }
}

static uint32_t tw_ascii(tw *w, const char *s) {
    uint32_t at = w->len;
    uint32_t n = (uint32_t)strlen(s) + 1;
    tw_lenmark(w, 0x70, n);
    for (uint32_t i = 0; i < n; i++) tw_u8(w, (uint8_t)s[i]);
    return at;
}

static uint32_t tw_utf16(tw *w, const char *s) {
    uint32_t at = w->len;
    uint32_t n = (uint32_t)strlen(s);
    tw_lenmark(w, 0x60, n);
    for (uint32_t i = 0; i < n; i++) {
        tw_u8(w, (uint8_t)s[i]);
        tw_u8(w, 0);
    }
    return at;
}

static void tw_ref(tw *w, uint32_t off) {
    int n = tw_width(off);
    tw_u8(w, (uint8_t)(0x80 | n));
    tw_le(w, off, n);
}

static void tw_begin(tw *w, uint8_t m) {
    tw_u8(w, m);
    w->st[w->d++] = w->len;
    tw_le(w, 0, 8);
}

static void tw_end(tw *w) {
    uint32_t at = w->st[--w->d];
    uint64_t last = w->len - 1;
    for (int i = 0; i < 8; i++) w->b[at + i] = (uint8_t)(last >> (8 * i));
}

/* Value for a dictionary entry. */
typedef struct {
    char kind; /* 's' string, 'i' int, 'd' double, 'f' float, 'b' bool */
    const char *s;
    int64_t i;
    double d;
} tv_in;

static void tw_value(tw *w, const tv_in *v) {
    switch (v->kind) {
    case 's': tw_utf16(w, v->s); break;
    case 'i': tw_int(w, (uint64_t)v->i); break;
    case 'd': tw_dbl(w, v->d); break;
    case 'f': tw_flt(w, (float)v->d); break;
    case 'b': tw_bool(w, (int)v->i); break;
    default: tw_null(w); break;
    }
}

/* NSXPCEncoder output for an NSMutableDictionary. class_ref, if
 * non-zero, is the offset of an earlier "$class" key: Foundation uniques
 * that ASCII key by pointer and writes a reference the second time. */
static void tw_nsdict(tw *w, const char *const *keys, const tv_in *vals,
                      int n, uint32_t class_ref) {
    tw_begin(w, 0xd0);
    if (class_ref) tw_ref(w, class_ref); else tw_ascii(w, "$class");
    tw_ascii(w, "NSMutableDictionary");
    tw_ascii(w, "NS.keys");
    tw_begin(w, 0xa0);
    for (int i = 0; i < n; i++) tw_utf16(w, keys[i]);
    tw_end(w);
    tw_ascii(w, "NS.objects");
    tw_begin(w, 0xa0);
    for (int i = 0; i < n; i++) tw_value(w, &vals[i]);
    tw_end(w);
    tw_end(w);
}

static void tw_nsarray_of_strings(tw *w, const char *const *items, int n) {
    tw_begin(w, 0xd0);
    tw_ascii(w, "$class");
    tw_ascii(w, "NSArray");
    tw_ascii(w, "NS.objects");
    tw_begin(w, 0xa0);
    for (int i = 0; i < n; i++) tw_utf16(w, items[i]);
    tw_end(w);
    tw_end(w);
}

/* Start an invocation: [selector, method type, [ (args) */
static void tw_invocation_begin(tw *w, const char *sel, const char *mtype) {
    tw_init(w);
    tw_begin(w, 0xa0);
    tw_ascii(w, sel);
    tw_ascii(w, mtype);
    tw_begin(w, 0xa0);
}

/* ... null for the reply block ] ] */
static void tw_invocation_end(tw *w) {
    tw_null(w);
    tw_end(w);
    tw_end(w);
}

/* ------------------------------------------------------------------ */
/* Test-side reply reader.                                             */
/* ------------------------------------------------------------------ */

enum { T_NULL = 1, T_INT, T_REAL, T_BOOL, T_STR, T_ERROR, T_DICT, T_OTHER };

typedef struct {
    int kind;
    int64_t i;
    double d;
    char s[128];
} tscalar;

typedef struct {
    int kind;
    int64_t i;
    double d;
    char s[128];
    int64_t err_code;
    char err_domain[64];
    int nkeys;
    char keys[16][64];
    tscalar vals[16];
} tval;

typedef struct {
    int handler_rc;
    int ok;               /* root decoded */
    char sig[256];
    int nargs;
    tval a[8];
    uint8_t raw[1024];
    uint32_t len;
} treply;

static uint64_t rd_le(const uint8_t *p, int n) {
    uint64_t v = 0;
    for (int i = 0; i < n; i++) v |= (uint64_t)p[i] << (8 * i);
    return v;
}

/* Decode one scalar or string at *off (resolving 0x8N back-references).
 * Returns 0 or -1. */
static int td_scalar_d(const uint8_t *b, uint32_t len, uint32_t *off,
                       tscalar *out, int depth) {
    uint8_t tag, hi, lo;
    if (*off >= len || depth > 4) return -1;
    tag = b[*off];
    hi = tag >> 4;
    lo = tag & 15;
    memset(out, 0, sizeof(*out));
    if (hi == 8) {
        uint32_t target;
        if (lo != 1 && lo != 2 && lo != 4 && lo != 8) return -1;
        if (*off + 1u + lo > len) return -1;
        target = (uint32_t)rd_le(b + *off + 1u, lo);
        if (target >= *off) return -1;
        if (td_scalar_d(b, len, &target, out, depth + 1) != 0) return -1;
        *off += 1u + lo;
        return 0;
    }
    if (hi == 1) {
        if (*off + 1 + lo > len) return -1;
        out->kind = T_INT;
        out->i = (int64_t)rd_le(b + *off + 1, lo);
        *off += 1 + lo;
        return 0;
    }
    if (tag == 0x23) {
        uint64_t bits = rd_le(b + *off + 1, 8);
        out->kind = T_REAL;
        memcpy(&out->d, &bits, 8);
        *off += 9;
        return 0;
    }
    if (tag == 0x22) {
        uint32_t bits = (uint32_t)rd_le(b + *off + 1, 4);
        float f;
        memcpy(&f, &bits, 4);
        out->kind = T_REAL;
        out->d = f;
        *off += 5;
        return 0;
    }
    if (tag == 0xb0 || tag == 0xc0) {
        out->kind = T_BOOL;
        out->i = (tag == 0xb0);
        *off += 1;
        return 0;
    }
    if (tag == 0xe0) {
        out->kind = T_NULL;
        *off += 1;
        return 0;
    }
    if (hi == 6 || hi == 7) {
        uint32_t n = lo, p = *off + 1;
        if (lo == 15) {
            int w = b[p] & 15;
            if ((b[p] >> 4) != 1) return -1;
            n = (uint32_t)rd_le(b + p + 1, w);
            p += 1 + w;
        }
        out->kind = T_STR;
        for (uint32_t i = 0; i < n && i < sizeof(out->s) - 1; i++)
            out->s[i] = (char)(hi == 6 ? b[p + 2 * i] : b[p + i]);
        if (hi == 6) {
            for (uint32_t i = 0; i < n; i++) {
                if (b[p + 2 * i + 1] != 0) return -1;
            }
            p += 2 * n;
        } else {
            if (n == 0 || b[p + n - 1] != 0) return -1;
            p += n;
        }
        *off = p;
        return 0;
    }
    return -1;
}

static int td_scalar(const uint8_t *b, uint32_t len, uint32_t *off,
                     tscalar *out) {
    return td_scalar_d(b, len, off, out, 0);
}

static int td_container(const uint8_t *b, uint32_t len, uint32_t off,
                        uint8_t marker, uint32_t *last) {
    if (off + 9 > len || b[off] != marker) return -1;
    *last = (uint32_t)rd_le(b + off + 1, 8);
    if (*last < off + 8 || *last >= len) return -1;
    return 0;
}

static int td_value(const uint8_t *b, uint32_t len, uint32_t *off, tval *v) {
    uint32_t last, p;
    memset(v, 0, sizeof(*v));
    if (*off < len && b[*off] == 0xd0) {
        tscalar k, cls;
        if (td_container(b, len, *off, 0xd0, &last) != 0) return -1;
        p = *off + 9;
        if (td_scalar(b, len, &p, &k) != 0 || strcmp(k.s, "$class") != 0) return -1;
        if (td_scalar(b, len, &p, &cls) != 0 || cls.kind != T_STR) return -1;
        if (strcmp(cls.s, "NSError") == 0) {
            v->kind = T_ERROR;
            while (p <= last) {
                tscalar key, val;
                if (td_scalar(b, len, &p, &key) != 0) return -1;
                if (td_scalar(b, len, &p, &val) != 0) return -1;
                if (strcmp(key.s, "NSCode") == 0) v->err_code = val.i;
                else if (strcmp(key.s, "NSDomain") == 0)
                    snprintf(v->err_domain, sizeof(v->err_domain), "%.63s", val.s);
            }
        } else if (strcmp(cls.s, "NSDictionary") == 0) {
            tscalar key;
            uint32_t alast, olast;
            v->kind = T_DICT;
            if (td_scalar(b, len, &p, &key) != 0 || strcmp(key.s, "NS.keys") != 0) return -1;
            if (td_container(b, len, p, 0xa0, &alast) != 0) return -1;
            p += 9;
            while (p <= alast) {
                tscalar kk;
                if (v->nkeys >= 16 || td_scalar(b, len, &p, &kk) != 0) return -1;
                snprintf(v->keys[v->nkeys++], 64, "%.63s", kk.s);
            }
            if (td_scalar(b, len, &p, &key) != 0 || strcmp(key.s, "NS.objects") != 0) return -1;
            if (td_container(b, len, p, 0xa0, &olast) != 0) return -1;
            p += 9;
            for (int i = 0; i < v->nkeys; i++) {
                if (p < len && b[p] == 0xd0) {
                    /* Nested NSArray/NSDictionary value (e.g. currentRoute):
                     * validate its container bounds and mark as T_OTHER. */
                    uint32_t nlast;
                    if (td_container(b, len, p, 0xd0, &nlast) != 0) return -1;
                    v->vals[i].kind = T_OTHER;
                    v->vals[i].i = (int64_t)p;
                    p = nlast + 1;
                } else if (td_scalar(b, len, &p, &v->vals[i]) != 0) {
                    return -1;
                }
            }
            if (p != olast + 1) return -1;
        } else if (strcmp(cls.s, "NSArray") == 0) {
            tscalar key;
            uint32_t olast;
            v->kind = T_OTHER;
            v->i = (int64_t)*off;
            if (td_scalar(b, len, &p, &key) != 0 || strcmp(key.s, "NS.objects") != 0) return -1;
            if (td_container(b, len, p, 0xa0, &olast) != 0) return -1;
            p = olast + 1;
        } else {
            return -1;
        }
        if (p != last + 1) return -1;
        *off = last + 1;
        return 0;
    }
    {
        tscalar s;
        if (td_scalar(b, len, off, &s) != 0) return -1;
        v->kind = s.kind;
        v->i = s.i;
        v->d = s.d;
        memcpy(v->s, s.s, sizeof(v->s));
        return 0;
    }
}

static void decode_reply(treply *r) {
    const uint8_t *b = r->raw;
    uint32_t len = r->len, last, alast, p;
    tscalar sig;
    r->ok = 0;
    if (len < 8 + 9 || memcmp(b, "bplist17", 8) != 0) return;
    if (td_container(b, len, 8, 0xa0, &last) != 0 || last != len - 1) return;
    p = 17;
    if (b[p++] != 0xe0) return;
    if (td_scalar(b, len, &p, &sig) != 0 || sig.kind != T_STR) return;
    snprintf(r->sig, sizeof(r->sig), "%s", sig.s);
    if (td_container(b, len, p, 0xa0, &alast) != 0 || alast != len - 1) return;
    p += 9;
    r->nargs = 0;
    while (p <= alast) {
        if (r->nargs >= 8 || td_value(b, len, &p, &r->a[r->nargs]) != 0) return;
        r->nargs++;
    }
    r->ok = (p == len);
}

/* ------------------------------------------------------------------ */
/* Driving the handler.                                                */
/* ------------------------------------------------------------------ */

static uint64_t g_seq = 0;

static int build_msg(uint8_t *out, uint32_t cap, const uint8_t *root,
                     uint32_t root_len, const char *replysig,
                     uint32_t *out_len) {
    xw_builder b;
    if (xw_builder_init(&b, out, cap) != XW_OK) return -1;
    xw_dict_begin(&b);
    xw_dict_add_uint64(&b, "f", 0x41);
    xw_dict_add_uint64(&b, "proxynum", 1);
    if (replysig != NULL) xw_dict_add_string(&b, "replysig", replysig);
    if (root != NULL) xw_dict_add_data(&b, "root", root, root_len);
    xw_dict_add_uint64(&b, "sequence", ++g_seq);
    xw_dict_end(&b);
    if (xw_builder_error(&b) != XW_OK) return -1;
    *out_len = xw_builder_len(&b);
    return 0;
}

static int run_raw(const uint8_t *root, uint32_t root_len, const char *replysig,
                   treply *r) {
    static uint8_t msgbuf[16384];
    static uint8_t repbuf[SVCHOST_MAX_REPLY_BODY];
    uint32_t mlen = 0;
    xw_reader rd, rr;
    xw_builder rb;
    xw_value v;
    memset(r, 0, sizeof(*r));
    if (build_msg(msgbuf, sizeof(msgbuf), root, root_len, replysig, &mlen) != 0) {
        r->handler_rc = -1000;
        return r->handler_rc;
    }
    if (xw_reader_init(&rd, msgbuf, mlen, NULL, 0) != XW_OK) {
        r->handler_rc = -1001;
        return r->handler_rc;
    }
    xw_builder_init(&rb, repbuf, sizeof(repbuf));
    r->handler_rc = audiosession_svchost_handler(&rd, &rb, NULL);
    if (r->handler_rc != 0) return r->handler_rc;
    if (xw_builder_error(&rb) != XW_OK ||
        xw_reader_init(&rr, repbuf, xw_builder_len(&rb), NULL, 0) != XW_OK ||
        xw_dict_find(&rr, "root", &v) != XW_OK) {
        r->handler_rc = -1002;
        return r->handler_rc;
    }
    {
        const uint8_t *p = NULL;
        uint32_t len = 0, desc = 0;
        if (xw_as_data(&v, &p, &len, &desc) != XW_OK || p == NULL ||
            len > sizeof(r->raw)) {
            r->handler_rc = -1003;
            return r->handler_rc;
        }
        memcpy(r->raw, p, len);
        r->len = len;
    }
    decode_reply(r);
    return 0;
}

static int run_tw(tw *w, const char *replysig, treply *r) {
    return run_raw(w->b, w->len, replysig, r);
}

/* Selectors, method types and reply block types as Foundation sends
 * them for SessionManagerXPCProtocol (23G90 extended types with the
 * offsets NSMethodSignature computes). */
#define SEL_CREATE "createSession:sourceAuditToken:sourceSessionID:nameOrDeviceUID:clientProcessName:clientProcessBundleID:useCaseIdentifier:reply:"
#define MT_CREATE  "v96@0:8Q16{?=[8I]}24I56@\"NSString\"60@\"NSString\"68@\"NSString\"76I84@?88"
#define RS_CREATE  "v44@?0@\"NSError\"8I16@\"NSObject<OS_xpc_object>\"20I28I32@\"NSString\"36"
#define SEL_SETP   "setProperties:values:MXProperties:batchStrategy:genericMXPipe:reply:"
#define MT_SETP    "v48@0:8I16@\"NSDictionary\"20B28i32B36@?40"
#define RS_SETP    "v24@?0@\"NSError\"8@\"NSArray\"16"
#define SEL_GETP   "getProperty:propertyName:MXProperty:reply:"
#define MT_GETP    "v40@0:8I16@\"NSString\"20B28@?32"
#define RS_GETP    "v28@?0@\"NSError\"8@\"<NSSecureCoding>\"16I24"
#define SEL_GETPS  "getProperties:properties:reply:"
#define MT_GETPS   "v36@0:8I16@\"NSArray\"20@?28"
#define RS_DICT2   "v32@?0@\"NSError\"8@\"NSDictionary\"16@\"NSDictionary\"24"
#define SEL_ACT    "activateSession:options:requestID:reply:"
#define MT_ACT     "v44@0:8I16Q20Q28@?36"
#define SEL_DEACT  "deactivateSession:options:priority:requestID:reply:"
#define MT_DEACT   "v52@0:8I16Q20@\"NSNumber\"28Q36@?44"
#define RS_ERR     "v16@?0@\"NSError\"8"
#define RS_STRING  "v24@?0@\"NSError\"8@\"NSString\"16"
#define RS_U32     "v20@?0@\"NSError\"8I16"
#define RS_BOOL    "v20@?0@\"NSError\"8B16"
#define RS_PERIOD  "v32@?0@\"NSError\"8d16Q24"

#define TYPE_PRIM 0x7072696du

static uint32_t create_session(uint32_t type, uint32_t source, treply *r) {
    tw w;
    uint32_t name_off;
    tw_invocation_begin(&w, SEL_CREATE, MT_CREATE);
    tw_int(&w, type);
    for (int i = 0; i < 8; i++) tw_int(&w, i == 5 ? 4242u : 0u); /* audit token, pid at [5] */
    tw_int(&w, source);
    name_off = tw_utf16(&w, "Yattee");
    tw_ref(&w, name_off);                 /* clientProcessName, uniqued */
    tw_utf16(&w, "stream.yattee.app");
    tw_int(&w, 0);
    tw_invocation_end(&w);
    run_tw(&w, RS_CREATE, r);
    if (r->handler_rc != 0 || !r->ok || r->nargs != 6 || r->a[1].kind != T_INT)
        return 0;
    return (uint32_t)r->a[1].i;
}

static void set_props(uint32_t sid, const char *const *keys, const tv_in *vals,
                      int n, treply *r) {
    tw w;
    tw_invocation_begin(&w, SEL_SETP, MT_SETP);
    tw_int(&w, sid);
    tw_nsdict(&w, keys, vals, n, 0);
    tw_bool(&w, 1);
    tw_int(&w, 0);
    tw_bool(&w, 0);
    tw_invocation_end(&w);
    run_tw(&w, RS_SETP, r);
}

static void set_category(uint32_t sid, const char *cat, const char *mode,
                         treply *r) {
    const char *keys[3] = { "AudioCategory", "AudioMode", "RouteSharingPolicy" };
    tv_in vals[3] = { { 's', cat, 0, 0 }, { 's', mode, 0, 0 }, { 'i', NULL, 0, 0 } };
    set_props(sid, keys, vals, 3, r);
}

static void get_prop(uint32_t sid, const char *name, int mx, treply *r) {
    tw w;
    tw_invocation_begin(&w, SEL_GETP, MT_GETP);
    tw_int(&w, sid);
    tw_utf16(&w, name);
    tw_bool(&w, mx);
    tw_invocation_end(&w);
    run_tw(&w, RS_GETP, r);
}

static void activate(uint32_t sid, int on, treply *r) {
    tw w;
    if (on) {
        tw_invocation_begin(&w, SEL_ACT, MT_ACT);
        tw_int(&w, sid);
        tw_int(&w, 0);
        tw_int(&w, 7);
    } else {
        tw_invocation_begin(&w, SEL_DEACT, MT_DEACT);
        tw_int(&w, sid);
        tw_int(&w, 1);
        tw_null(&w);
        tw_int(&w, 8);
    }
    tw_invocation_end(&w);
    run_tw(&w, RS_ERR, r);
}

static int reply_is_success(const treply *r, const char *sig, int nargs) {
    return r->handler_rc == 0 && r->ok && strcmp(r->sig, sig) == 0 &&
           r->nargs == nargs && r->a[0].kind == T_NULL;
}

static int reply_is_error(const treply *r, const char *sig, int nargs,
                          int64_t code) {
    return r->handler_rc == 0 && r->ok && strcmp(r->sig, sig) == 0 &&
           r->nargs == nargs && r->a[0].kind == T_ERROR &&
           r->a[0].err_code == code &&
           strcmp(r->a[0].err_domain, "NSOSStatusErrorDomain") == 0;
}

/* ------------------------------------------------------------------ */
/* Tests.                                                              */
/* ------------------------------------------------------------------ */

static void test_trace_child(void) {
    int fds[2];
    pid_t pid;
    char buf[4096];
    ssize_t n, total = 0;
    int status = 0;
    if (pipe(fds) != 0) {
        CHECK(0, "pipe");
        return;
    }
    pid = fork();
    if (pid == 0) {
        treply r;
        close(fds[0]);
        dup2(fds[1], 2);
        setenv(AUDIOSESSION_ENV_TRACE, "1", 1);
        audiosession_reset();
        create_session(TYPE_PRIM, 0, &r);
        activate(0x77u, 1, &r);
        run_raw((const uint8_t *)"junk", 4, NULL, &r);
        _exit(r.handler_rc == SVCHOST_ERR_BAD_MESSAGE ? 0 : 3);
    }
    close(fds[1]);
    while ((n = read(fds[0], buf + total, sizeof(buf) - 1 - (size_t)total)) > 0)
        total += n;
    buf[total] = '\0';
    close(fds[0]);
    waitpid(pid, &status, 0);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0, "trace child status %d", status);
    CHECK(strstr(buf, "[audiosession] createSession:") != NULL &&
          strstr(buf, " ok ret=0x1a5e0001") != NULL, "trace create line: %s", buf);
    CHECK(strstr(buf, "activateSession:options:requestID:reply: arg0=0x77 error=561210739") != NULL,
          "trace error line: %s", buf);
    CHECK(strstr(buf, "malformed request") != NULL, "trace malformed line");
}

static void test_init(void) {
    unsetenv(AUDIOSESSION_ENV_ENABLE);
    g_reg_calls = 0;
    CHECK(audiosession_init() == KERN_SUCCESS, "init");
    CHECK(g_reg_calls == 1, "registered once (%d)", g_reg_calls);
    CHECK(strcmp(g_reg_name, "com.apple.audio.AudioSession") == 0, "name %s", g_reg_name);
    CHECK(g_reg_handler == audiosession_svchost_handler, "handler");
    CHECK(audiosession_init() == KERN_SUCCESS && g_reg_calls == 2, "idempotent re-register");

    setenv(AUDIOSESSION_ENV_ENABLE, "0", 1);
    g_reg_calls = 0;
    CHECK(audiosession_init() == KERN_SUCCESS && g_reg_calls == 0, "disabled by env");
    setenv(AUDIOSESSION_ENV_ENABLE, "1", 1);
    CHECK(audiosession_init() == KERN_SUCCESS && g_reg_calls == 1, "enabled by env=1");
    unsetenv(AUDIOSESSION_ENV_ENABLE);

    g_reg_rc = KERN_NO_SPACE;
    CHECK(audiosession_init() == KERN_NO_SPACE, "register error propagates");
    g_reg_rc = 0;
}

static void test_golden_bytes(void) {
    treply r;
    static const uint8_t expect[] = {
        'b','p','l','i','s','t','1','7',
        0xa0, 0x30,0,0,0,0,0,0,0,
        0xe0,
        0x7f, 0x11, 0x12,
        'v','1','6','@','?','0','@','"','N','S','E','r','r','o','r','"','8',0,
        0xa0, 0x30,0,0,0,0,0,0,0,
        0xe0,
    };
    uint32_t sid;
    audiosession_reset();
    sid = create_session(TYPE_PRIM, 0, &r);
    CHECK(sid != 0, "golden: create");
    activate(sid, 1, &r);
    CHECK(r.len == sizeof(expect) && memcmp(r.raw, expect, sizeof(expect)) == 0,
          "activate reply bytes (len %u)", r.len);

    /* getProperty MaximumNumberOfOutputChannels: [..., e0, 11 02, 11 00]. */
    get_prop(sid, "MaximumNumberOfOutputChannels", 1, &r);
    {
        static const uint8_t tail[] = { 0xe0, 0x11, 0x02, 0x11, 0x00 };
        CHECK(r.len > sizeof(tail) &&
              memcmp(r.raw + r.len - sizeof(tail), tail, sizeof(tail)) == 0,
              "max channels reply tail");
        CHECK(r.raw[17] == 0xe0 && r.raw[18] == 0x7f && r.raw[19] == 0x11 &&
              r.raw[20] == (uint8_t)(strlen(RS_GETP) + 1), "sig marker");
    }
}

static void test_create_sessions(void) {
    treply r;
    uint32_t prim, prim2, s2, s3;
    audiosession_info_t info;
    audiosession_reset();
    CHECK(audiosession_session_count() == 0, "empty");

    prim = create_session(TYPE_PRIM, 0, &r);
    CHECK(reply_is_success(&r, RS_CREATE, 6), "create reply shape rc=%d ok=%d sig=%s n=%d",
          r.handler_rc, r.ok, r.sig, r.nargs);
    CHECK(prim == 0x1a5e0001u, "primary id 0x%x", prim);
    CHECK(r.a[2].kind == T_NULL, "no device time block");
    CHECK(r.a[3].kind == T_INT && r.a[3].i == 0, "timing slot 0");
    CHECK(r.a[4].kind == T_INT && r.a[4].i == prim, "source session = own id");
    CHECK(r.a[5].kind == T_NULL, "nil session description string");

    prim2 = create_session(TYPE_PRIM, 0, &r);
    CHECK(prim2 == prim, "primary reused (0x%x)", prim2);
    s2 = create_session(0x61757870u /* 'auxp' */, prim, &r);
    CHECK(s2 != 0 && s2 != prim, "second session 0x%x", s2);
    CHECK(r.a[4].i == prim, "source session echoed");
    s3 = create_session(0x61757870u, 0, &r);
    CHECK(s3 != 0 && s3 != s2 && s3 != prim, "third session");
    CHECK(audiosession_session_count() == 3, "three sessions");

    CHECK(audiosession_get_info(prim, &info) == 0, "info primary");
    CHECK(info.is_primary && info.session_type == TYPE_PRIM && !info.active,
          "primary defaults");
    CHECK(strcmp(info.category, "SoloAmbientSound") == 0 &&
          strcmp(info.mode, "Default") == 0, "default category/mode");
    CHECK(info.preferred_sample_rate == 48000.0, "default preferred rate");
    CHECK(info.preferred_output_channels == 2, "default preferred channels");
    CHECK(audiosession_get_info(s2, &info) == 0 && !info.is_primary &&
          info.source_session_id == prim, "aux info");
    CHECK(audiosession_get_info(0xdeadu, &info) == -1, "unknown info");

    /* Table exhaustion. */
    for (int i = 0; i < AUDIOSESSION_MAX_SESSIONS; i++) create_session(0x61757870u, 0, &r);
    CHECK(audiosession_session_count() == AUDIOSESSION_MAX_SESSIONS, "table full");
    {
        tw w;
        tw_invocation_begin(&w, SEL_CREATE, MT_CREATE);
        tw_int(&w, 0x61757870u);
        for (int i = 0; i < 8; i++) tw_int(&w, 0);
        tw_int(&w, 0);
        tw_utf16(&w, "x");
        tw_utf16(&w, "x");
        tw_utf16(&w, "x");
        tw_int(&w, 0);
        tw_invocation_end(&w);
        run_tw(&w, RS_CREATE, &r);
        CHECK(reply_is_error(&r, RS_CREATE, 6, AUDIOSESSION_ERR_NO_RESOURCE), "no resource");
        CHECK(r.a[1].kind == T_INT && r.a[1].i == 0, "zero id on error");
    }
    /* The primary is still found while the table is full. */
    CHECK(create_session(TYPE_PRIM, 0, &r) == prim, "primary lookup when full");
}

static void test_category_and_activation(void) {
    treply r;
    uint32_t sid, other;
    audiosession_info_t info;
    audiosession_reset();
    sid = create_session(TYPE_PRIM, 0, &r);
    other = create_session(0x61757870u, 0, &r);

    /* Swift-Radio-Pro: setCategory(.playback, mode: .default). */
    set_category(sid, "MediaPlayback", "Default", &r);
    CHECK(reply_is_success(&r, RS_SETP, 2), "setCategory playback ok (rc=%d ok=%d n=%d k=%d)",
          r.handler_rc, r.ok, r.nargs, r.a[0].kind);
    CHECK(r.a[1].kind == T_NULL, "nil failure array");
    CHECK(audiosession_get_info(sid, &info) == 0 &&
          strcmp(info.category, "MediaPlayback") == 0 &&
          strcmp(info.mode, "Default") == 0, "category stored");

    /* mpv: AVAudioSessionCategoryPlayback + AVAudioSessionModeMoviePlayback. */
    set_category(sid, "AVAudioSessionCategoryPlayback", "AVAudioSessionModeMoviePlayback", &r);
    CHECK(reply_is_success(&r, RS_SETP, 2), "AVAS spelling ok");
    CHECK(audiosession_get_info(sid, &info) == 0 &&
          strcmp(info.category, "MediaPlayback") == 0 &&
          strcmp(info.mode, "MoviePlayback") == 0, "AVAS names mapped to MX");

    set_category(sid, "AmbientSound", "Default", &r);
    CHECK(reply_is_success(&r, RS_SETP, 2), "ambient ok");
    set_category(sid, "PlayAndRecord", "VoiceChat", &r);
    CHECK(reply_is_success(&r, RS_SETP, 2), "playAndRecord ok");
    CHECK(audiosession_get_info(sid, &info) == 0 &&
          strcmp(info.category, "PlayAndRecord") == 0 &&
          strcmp(info.mode, "VoiceChat") == 0, "playAndRecord stored");

    /* Invalid category: NSError -50, nothing applied. */
    set_category(sid, "NotACategory", "Default", &r);
    CHECK(reply_is_error(&r, RS_SETP, 2, -50), "bad category rejected (k=%d code=%lld)",
          r.a[0].kind, (long long)r.a[0].err_code);
    CHECK(audiosession_get_info(sid, &info) == 0 &&
          strcmp(info.category, "PlayAndRecord") == 0, "state unchanged after bad category");
    set_category(sid, "MediaPlayback", "NoSuchMode", &r);
    CHECK(reply_is_error(&r, RS_SETP, 2, -50), "bad mode rejected");
    CHECK(audiosession_get_info(sid, &info) == 0 &&
          strcmp(info.category, "PlayAndRecord") == 0, "batch is atomic");
    {
        const char *keys[1] = { "AudioCategory" };
        tv_in vals[1] = { { 'i', NULL, 5, 0 } };
        set_props(sid, keys, vals, 1, &r);
        CHECK(reply_is_error(&r, RS_SETP, 2, -50), "non-string category rejected");
        vals[0].kind = 's';
        vals[0].s = "";
        set_props(sid, keys, vals, 1, &r);
        CHECK(reply_is_error(&r, RS_SETP, 2, -50), "empty category rejected");
    }
    {
        const char *keys[1] = { "RouteSharingPolicy" };
        tv_in vals[1] = { { 'i', NULL, 9, 0 } };
        set_props(sid, keys, vals, 1, &r);
        CHECK(reply_is_error(&r, RS_SETP, 2, -50), "bad route sharing policy");
        vals[0].i = 1;
        set_props(sid, keys, vals, 1, &r);
        CHECK(reply_is_success(&r, RS_SETP, 2) &&
              audiosession_get_info(sid, &info) == 0 && info.route_sharing_policy == 1,
              "route sharing policy stored");
    }
    {
        const char *keys[1] = { "MaximumNumberOfOutputChannels" };
        tv_in vals[1] = { { 'i', NULL, 8, 0 } };
        set_props(sid, keys, vals, 1, &r);
        CHECK(reply_is_error(&r, RS_SETP, 2, -50), "read-only property rejected");
    }
    set_category(0x99999u, "MediaPlayback", "Default", &r);
    CHECK(reply_is_error(&r, RS_SETP, 2, AUDIOSESSION_ERR_EXPIRED), "unknown session '!ses'");

    /* setActive(true/false). */
    activate(sid, 1, &r);
    CHECK(reply_is_success(&r, RS_ERR, 1), "activate ok");
    CHECK(audiosession_get_info(sid, &info) == 0 && info.active && info.activations == 1,
          "active");
    get_prop(sid, "IsActive", 1, &r);
    CHECK(reply_is_success(&r, RS_GETP, 3) && r.a[1].kind == T_BOOL && r.a[1].i == 1,
          "IsActive true");
    CHECK(audiosession_get_info(other, &info) == 0 && !info.active, "other session inactive");
    activate(sid, 1, &r);
    CHECK(reply_is_success(&r, RS_ERR, 1) && audiosession_get_info(sid, &info) == 0 &&
          info.activations == 2, "re-activate ok");
    activate(sid, 0, &r);
    CHECK(reply_is_success(&r, RS_ERR, 1), "deactivate ok");
    CHECK(audiosession_get_info(sid, &info) == 0 && !info.active && info.deactivations == 1,
          "inactive");
    get_prop(sid, "IsActive", 1, &r);
    CHECK(r.a[1].kind == T_BOOL && r.a[1].i == 0, "IsActive false");
    activate(sid, 0, &r);
    CHECK(reply_is_success(&r, RS_ERR, 1), "deactivate inactive ok");
    activate(0x4242u, 1, &r);
    CHECK(reply_is_error(&r, RS_ERR, 1, AUDIOSESSION_ERR_EXPIRED), "activate unknown");
    activate(0, 0, &r);
    CHECK(reply_is_error(&r, RS_ERR, 1, AUDIOSESSION_ERR_EXPIRED), "deactivate id 0");

    /* Activation with a non-integer session argument. */
    {
        tw w;
        tw_invocation_begin(&w, SEL_ACT, MT_ACT);
        tw_utf16(&w, "x");
        tw_int(&w, 0);
        tw_int(&w, 0);
        tw_invocation_end(&w);
        run_tw(&w, RS_ERR, &r);
        CHECK(reply_is_error(&r, RS_ERR, 1, -50), "activate bad arg type");
    }
}

static void test_properties(void) {
    treply r;
    uint32_t sid;
    audiosession_info_t info;
    audiosession_reset();
    sid = create_session(TYPE_PRIM, 0, &r);

    get_prop(sid, "MaximumNumberOfOutputChannels", 1, &r);
    CHECK(reply_is_success(&r, RS_GETP, 3) && r.a[1].kind == T_INT && r.a[1].i == 2 &&
          r.a[2].kind == T_INT && r.a[2].i == 0, "maximumOutputNumberOfChannels == 2");
    get_prop(sid, "CurrentAudioHardwareOutputNumberChannels", 1, &r);
    CHECK(r.a[1].kind == T_INT && r.a[1].i == 2, "outputNumberOfChannels == 2");
    get_prop(sid, "outputNumberOfChannels", 0, &r);
    CHECK(r.a[1].kind == T_INT && r.a[1].i == 2, "AVAS outputNumberOfChannels == 2");
    get_prop(sid, "CurrentOutputSampleRate", 1, &r);
    CHECK(r.a[1].kind == T_REAL && r.a[1].d == 48000.0, "sampleRate == 48000");
    get_prop(sid, "CurrentInputSampleRate", 1, &r);
    CHECK(r.a[1].kind == T_REAL && r.a[1].d == 48000.0, "input sampleRate == 48000");
    get_prop(sid, "PreferredOutputSampleRate", 1, &r);
    CHECK(r.a[1].kind == T_REAL && r.a[1].d == 48000.0, "preferredSampleRate default 48000");
    get_prop(sid, "CurrentOutputDeviceBufferSize", 1, &r);
    CHECK(r.a[1].kind == T_INT && r.a[1].i == 256, "IO buffer 256 frames");
    get_prop(sid, "PreferredAudioHardwareIOBufferFrameDuration", 1, &r);
    CHECK(r.a[1].kind == T_REAL && r.a[1].d > 0.00533 && r.a[1].d < 0.00534,
          "preferred IO duration ~0.00533 (%f)", r.a[1].d);
    get_prop(sid, "IOBufferDuration", 0, &r);
    CHECK(r.a[1].kind == T_REAL && r.a[1].d == 256.0 / 48000.0, "IOBufferDuration");
    get_prop(sid, "UserVolume", 1, &r);
    CHECK(r.a[1].kind == T_REAL && r.a[1].d == 1.0, "outputVolume 1.0");
    get_prop(sid, "AudioCategory", 1, &r);
    CHECK(r.a[1].kind == T_STR && strcmp(r.a[1].s, "SoloAmbientSound") == 0,
          "default category string");
    get_prop(sid, "NoSuchProperty", 1, &r);
    CHECK(reply_is_success(&r, RS_GETP, 3) && r.a[1].kind == T_NULL, "unknown -> nil");
    get_prop(0x5555u, "UserVolume", 1, &r);
    CHECK(reply_is_error(&r, RS_GETP, 3, AUDIOSESSION_ERR_EXPIRED) && r.a[1].kind == T_NULL,
          "getProperty unknown session");

    /* Preferred values round trip. */
    {
        const char *keys[3] = { "PreferredOutputSampleRate",
                                "PreferredAudioHardwareIOBufferFrameDuration",
                                "PreferredNumberOfOutputChannels" };
        tv_in vals[3] = { { 'd', NULL, 0, 44100.0 }, { 'd', NULL, 0, 0.01 },
                          { 'i', NULL, 1, 0 } };
        set_props(sid, keys, vals, 3, &r);
        CHECK(reply_is_success(&r, RS_SETP, 2), "preferred set ok");
        CHECK(audiosession_get_info(sid, &info) == 0 &&
              info.preferred_sample_rate == 44100.0 &&
              info.preferred_io_buffer_duration == 0.01 &&
              info.preferred_output_channels == 1, "preferred stored");
        get_prop(sid, "PreferredOutputSampleRate", 1, &r);
        CHECK(r.a[1].kind == T_REAL && r.a[1].d == 44100.0, "preferred rate read back");
        get_prop(sid, "CurrentOutputSampleRate", 1, &r);
        CHECK(r.a[1].d == 48000.0, "hardware rate stays 48000");
        get_prop(sid, "CurrentOutputDeviceBufferSize", 1, &r);
        CHECK(r.a[1].kind == T_INT && r.a[1].i == 480, "10 ms -> 480 frames (%lld)",
              (long long)r.a[1].i);
        get_prop(sid, "PreferredNumberOfOutputChannels", 1, &r);
        CHECK(r.a[1].kind == T_INT && r.a[1].i == 1, "preferred channels read back");
    }
    {
        const char *keys[1] = { "PreferredOutputSampleRate" };
        tv_in vals[1] = { { 'd', NULL, 0, -1.0 } };
        set_props(sid, keys, vals, 1, &r);
        CHECK(reply_is_error(&r, RS_SETP, 2, -50), "negative rate rejected");
        vals[0].d = 500000.0;
        set_props(sid, keys, vals, 1, &r);
        CHECK(reply_is_error(&r, RS_SETP, 2, -50), "huge rate rejected");
        vals[0].kind = 'i';
        vals[0].i = 96000;
        set_props(sid, keys, vals, 1, &r);
        CHECK(reply_is_success(&r, RS_SETP, 2) && audiosession_get_info(sid, &info) == 0 &&
              info.preferred_sample_rate == 96000.0, "integer NSNumber rate accepted");
        vals[0].kind = 'd';
        vals[0].d = 0.0;
        set_props(sid, keys, vals, 1, &r);
        CHECK(reply_is_success(&r, RS_SETP, 2) && audiosession_get_info(sid, &info) == 0 &&
              info.preferred_sample_rate == 48000.0, "0 clears preference");
    }
    {
        const char *keys[1] = { "PreferredAudioHardwareIOBufferFrameDuration" };
        tv_in vals[1] = { { 'd', NULL, 0, 2.0 } };
        set_props(sid, keys, vals, 1, &r);
        CHECK(reply_is_error(&r, RS_SETP, 2, -50), "2 s IO buffer rejected");
        vals[0].d = 0.0001;
        set_props(sid, keys, vals, 1, &r);
        CHECK(reply_is_success(&r, RS_SETP, 2), "tiny IO buffer accepted");
        get_prop(sid, "CurrentOutputDeviceBufferSize", 1, &r);
        CHECK(r.a[1].i == 32, "IO frames clamped to 32");
        vals[0].kind = 'f';
        vals[0].d = 0.02;
        set_props(sid, keys, vals, 1, &r);
        get_prop(sid, "CurrentOutputDeviceBufferSize", 1, &r);
        CHECK(reply_is_success(&r, RS_GETP, 3) && r.a[1].i == 960, "float NSNumber 20 ms -> 960");
    }
    {
        const char *keys[1] = { "PreferredNumberOfOutputChannels" };
        tv_in vals[1] = { { 'i', NULL, 6, 0 } };
        set_props(sid, keys, vals, 1, &r);
        CHECK(reply_is_error(&r, RS_SETP, 2, -50), "6 channels > maximum rejected");
        vals[0].kind = 'b';
        vals[0].i = 1;
        set_props(sid, keys, vals, 1, &r);
        CHECK(reply_is_error(&r, RS_SETP, 2, -50), "bool channel count rejected");
    }
    {
        const char *keys[1] = { "PreferredAudioHardwareIOBufferFrames" };
        tv_in vals[1] = { { 'b', NULL, 1, 0 } };
        set_props(sid, keys, vals, 1, &r);
        CHECK(reply_is_error(&r, RS_SETP, 2, -50), "bool IO frames rejected");
        vals[0].kind = 'd';
        vals[0].d = 511.5;
        set_props(sid, keys, vals, 1, &r);
        CHECK(reply_is_error(&r, RS_SETP, 2, -50), "fractional IO frames rejected");
        vals[0].d = 512.0;
        set_props(sid, keys, vals, 1, &r);
        get_prop(sid, "CurrentOutputDeviceBufferSize", 1, &r);
        CHECK(r.a[1].kind == T_INT && r.a[1].i == 512, "real 512 frames accepted (%lld)",
              (long long)r.a[1].i);
    }
    /* AVPlayer/AVSampleBufferAudioRenderer A/V sync reads output latency;
     * nil reads as 0 and leaves video ahead of audio. */
    {
        static const char *const names[] = { "CurrentOutputLatency", "outputLatency",
                                             "CurrentInputLatency", "inputLatency" };
        for (int i = 0; i < 4; i++) {
            get_prop(sid, names[i], 1, &r);
            CHECK(reply_is_success(&r, RS_GETP, 3) && r.a[1].kind == T_REAL &&
                  r.a[1].d > 0.0 && r.a[1].d < 0.1, "%s positive seconds", names[i]);
        }
        {
            const char *keys[1] = { "CurrentOutputLatency" };
            tv_in vals[1] = { { 'd', NULL, 0, 0.5 } };
            treply r2;
            set_props(sid, keys, vals, 1, &r2);
            CHECK(reply_is_error(&r2, RS_SETP, 2, -50), "output latency read-only");
        }
    }
    /* Generic store: category option keys round-trip. */
    {
        const char *keys[3] = { "InterruptionStyle", "CategoryCustomization_DefaultBuiltInRoute",
                                "WantsToPauseSpokenAudio" };
        tv_in vals[3] = { { 'i', NULL, 32, 0 }, { 's', "Speaker", 0, 0 }, { 'b', NULL, 1, 0 } };
        set_props(sid, keys, vals, 3, &r);
        CHECK(reply_is_success(&r, RS_SETP, 2), "options set ok");
        CHECK(audiosession_get_info(sid, &info) == 0 && info.interruption_style == 32,
              "interruption style stored");
        get_prop(sid, "CategoryCustomization_DefaultBuiltInRoute", 1, &r);
        CHECK(r.a[1].kind == T_STR && strcmp(r.a[1].s, "Speaker") == 0, "generic string");
        get_prop(sid, "WantsToPauseSpokenAudio", 1, &r);
        CHECK(r.a[1].kind == T_BOOL && r.a[1].i == 1, "generic bool");
        get_prop(sid, "InterruptionStyle", 1, &r);
        CHECK(r.a[1].kind == T_INT && r.a[1].i == 32, "interruption style read");
    }

    /* getProperties: a dictionary of the known names. */
    {
        tw w;
        static const char *names[4] = { "MaximumNumberOfOutputChannels",
                                        "CurrentOutputSampleRate", "Bogus",
                                        "AudioCategory" };
        tw_invocation_begin(&w, SEL_GETPS, MT_GETPS);
        tw_int(&w, sid);
        tw_nsarray_of_strings(&w, names, 4);
        tw_invocation_end(&w);
        run_tw(&w, RS_DICT2, &r);
        CHECK(reply_is_success(&r, RS_DICT2, 3), "getProperties ok");
        CHECK(r.a[1].kind == T_DICT && r.a[1].nkeys == 3, "three known entries (%d)",
              r.a[1].nkeys);
        CHECK(strcmp(r.a[1].keys[0], "MaximumNumberOfOutputChannels") == 0 &&
              r.a[1].vals[0].kind == T_INT && r.a[1].vals[0].i == 2, "dict max channels");
        CHECK(strcmp(r.a[1].keys[1], "CurrentOutputSampleRate") == 0 &&
              r.a[1].vals[1].kind == T_REAL && r.a[1].vals[1].d == 48000.0, "dict rate");
        CHECK(strcmp(r.a[1].keys[2], "AudioCategory") == 0 &&
              r.a[1].vals[2].kind == T_STR, "dict category");
        CHECK(r.a[2].kind == T_NULL, "nil error dictionary");
    }
    /* Many names: the dictionary is bounded so the reply always fits. */
    {
        tw w;
        static const char *names[14] = {
            "PreferredAudioHardwareIOBufferFrameDuration", "CurrentAudioHardwareOutputNumberChannels",
            "CurrentAudioHardwareInputNumberChannels", "MaximumNumberOfOutputChannels",
            "MaximumNumberOfInputChannels", "CurrentOutputDeviceBufferSize",
            "CurrentInputDeviceBufferSize", "PreferredOutputSampleRate",
            "PreferredInputSampleRate", "CurrentAudioHardwareSampleRate",
            "CurrentOutputSampleRate", "CurrentInputSampleRate", "UserVolume", "AudioMode" };
        tw_invocation_begin(&w, SEL_GETPS, MT_GETPS);
        tw_int(&w, sid);
        tw_nsarray_of_strings(&w, names, 14);
        tw_invocation_end(&w);
        run_tw(&w, RS_DICT2, &r);
        CHECK(reply_is_success(&r, RS_DICT2, 3) && r.a[1].kind == T_DICT &&
              r.a[1].nkeys >= 6 && r.a[1].nkeys <= 12, "bounded dictionary (%d keys, len %u)",
              r.a[1].nkeys, r.len);
    }
}

static void test_other_selectors(void) {
    treply r;
    uint32_t sid;
    tw w;
    audiosession_reset();
    sid = create_session(TYPE_PRIM, 0, &r);

    tw_invocation_begin(&w, "pingWithReply:", "v24@0:8@?16");
    tw_invocation_end(&w);
    run_tw(&w, RS_STRING, &r);
    CHECK(reply_is_success(&r, RS_STRING, 2) && r.a[1].kind == T_NULL, "ping");

    tw_invocation_begin(&w, "getPropertiesForCache:reply:", "v28@0:8I16@?20");
    tw_int(&w, sid);
    tw_invocation_end(&w);
    run_tw(&w, RS_DICT2, &r);
    CHECK(reply_is_success(&r, RS_DICT2, 3) && r.a[1].kind == T_NULL &&
          r.a[2].kind == T_NULL, "getPropertiesForCache nil dictionaries");

    tw_invocation_begin(&w, "createAudioApplicationForSpecification:reply:",
                        "v32@0:8@\"AVAudioApplicationSpecification\"16@?24");
    tw_null(&w);
    tw_invocation_end(&w);
    run_tw(&w, RS_U32, &r);
    CHECK(reply_is_success(&r, RS_U32, 2) && r.a[1].kind == T_INT && r.a[1].i != 0,
          "audio application client id");

    tw_invocation_begin(&w, "verifySessionExists:reply:", "v28@0:8I16@?20");
    tw_int(&w, sid);
    tw_invocation_end(&w);
    run_tw(&w, RS_BOOL, &r);
    CHECK(reply_is_success(&r, RS_BOOL, 2) && r.a[1].kind == T_BOOL && r.a[1].i == 1,
          "session exists");

    tw_invocation_begin(&w, "getIOControllerPeriod:decoupledInput:reply:", "v32@0:8I16B20@?24");
    tw_int(&w, sid);
    tw_bool(&w, 0);
    tw_invocation_end(&w);
    run_tw(&w, RS_PERIOD, &r);
    CHECK(reply_is_success(&r, RS_PERIOD, 3) && r.a[1].kind == T_REAL &&
          r.a[1].d == 256.0 / 48000.0 && r.a[2].kind == T_INT && r.a[2].i == 256,
          "IO controller period");

    /* Unknown selector with its own reply type: success, typed zeros. */
    tw_invocation_begin(&w, "setSessionPlayState:playState:playerType:playerRef:modes:reply:",
                        "v48@0:8I16I20I24@\"NSString\"28I36@?40");
    tw_int(&w, sid);
    tw_int(&w, 1);
    tw_int(&w, 2);
    tw_null(&w);
    tw_int(&w, 0);
    tw_invocation_end(&w);
    run_tw(&w, "v40@?0@\"NSError\"8I16B20d24@\"NSString\"32", &r);
    CHECK(reply_is_success(&r, "v40@?0@\"NSError\"8I16B20d24@\"NSString\"32", 5) &&
          r.a[1].kind == T_INT && r.a[1].i == 0 && r.a[2].kind == T_BOOL && r.a[2].i == 0 &&
          r.a[3].kind == T_REAL && r.a[3].d == 0.0 && r.a[4].kind == T_NULL,
          "generic typed defaults");

    /* No replysig key: the 23G90 block type for the selector is used. */
    activate(sid, 1, &r);
    {
        tw_invocation_begin(&w, SEL_ACT, MT_ACT);
        tw_int(&w, sid);
        tw_int(&w, 0);
        tw_int(&w, 1);
        tw_invocation_end(&w);
        run_tw(&w, NULL, &r);
        CHECK(reply_is_success(&r, RS_ERR, 1), "fallback sig for activate");
        tw_invocation_begin(&w, SEL_GETP, MT_GETP);
        tw_int(&w, sid);
        tw_utf16(&w, "MaximumNumberOfOutputChannels");
        tw_bool(&w, 1);
        tw_invocation_end(&w);
        run_tw(&w, NULL, &r);
        CHECK(reply_is_success(&r, RS_GETP, 3) && r.a[1].i == 2, "fallback sig for getProperty");
        tw_invocation_begin(&w, SEL_CREATE, MT_CREATE);
        tw_int(&w, TYPE_PRIM);
        for (int i = 0; i < 8; i++) tw_int(&w, 0);
        tw_int(&w, 0);
        tw_utf16(&w, "a");
        tw_utf16(&w, "b");
        tw_utf16(&w, "c");
        tw_int(&w, 0);
        tw_invocation_end(&w);
        run_tw(&w, NULL, &r);
        CHECK(reply_is_success(&r, RS_CREATE, 6) && r.a[1].i == sid, "fallback sig for create");
    }
    /* A replysig that is not a block type falls back too. */
    tw_invocation_begin(&w, "pingWithReply:", "v24@0:8@?16");
    tw_invocation_end(&w);
    run_tw(&w, "garbage", &r);
    CHECK(reply_is_success(&r, RS_STRING, 2), "bad replysig ignored");
    /* A malformed replysig the encoder cannot walk. */
    run_tw(&w, "v16@?0@\"NSError", &r);
    CHECK(r.handler_rc == SVCHOST_ERR_NO_MEMORY, "unwalkable replysig rejected (%d)",
          r.handler_rc);
    run_tw(&w, "v16@0:8", &r);
    CHECK(r.handler_rc == SVCHOST_ERR_NO_MEMORY, "replysig without block rejected");

    /* destroySession, then the session is gone. */
    {
        uint32_t aux = create_session(0x61757870u, 0, &r);
        tw_invocation_begin(&w, "destroySession:reply:", "v28@0:8I16@?20");
        tw_int(&w, aux);
        tw_invocation_end(&w);
        run_tw(&w, RS_ERR, &r);
        CHECK(reply_is_success(&r, RS_ERR, 1), "destroy ok");
        tw_invocation_begin(&w, "verifySessionExists:reply:", "v28@0:8I16@?20");
        tw_int(&w, aux);
        tw_invocation_end(&w);
        run_tw(&w, RS_BOOL, &r);
        CHECK(r.a[1].kind == T_BOOL && r.a[1].i == 0, "destroyed session gone");
        activate(aux, 1, &r);
        CHECK(reply_is_error(&r, RS_ERR, 1, AUDIOSESSION_ERR_EXPIRED), "destroyed -> !ses");
        CHECK(audiosession_session_count() == 1, "one session left");
    }
}

static void test_malformed(void) {
    treply r;
    tw w;
    uint32_t sid;
    audiosession_reset();
    sid = create_session(TYPE_PRIM, 0, &r);

    /* No root at all. */
    run_raw(NULL, 0, RS_ERR, &r);
    CHECK(r.handler_rc == SVCHOST_ERR_BAD_MESSAGE, "missing root");
    run_raw((const uint8_t *)"bplist16\xa0", 9, RS_ERR, &r);
    CHECK(r.handler_rc == SVCHOST_ERR_BAD_MESSAGE, "bad magic");
    /* A reply-shaped root (null first) is not an invocation. */
    tw_init(&w);
    tw_begin(&w, 0xa0);
    tw_null(&w);
    tw_ascii(&w, RS_ERR);
    tw_begin(&w, 0xa0);
    tw_null(&w);
    tw_end(&w);
    tw_end(&w);
    run_tw(&w, RS_ERR, &r);
    CHECK(r.handler_rc == SVCHOST_ERR_BAD_MESSAGE, "reply as request");
    /* Top-level dictionary instead of array. */
    tw_init(&w);
    tw_begin(&w, 0xd0);
    tw_ascii(&w, SEL_ACT);
    tw_ascii(&w, MT_ACT);
    tw_end(&w);
    run_tw(&w, RS_ERR, &r);
    CHECK(r.handler_rc == SVCHOST_ERR_BAD_MESSAGE, "dict top");
    /* End offset past the buffer. */
    tw_invocation_begin(&w, SEL_ACT, MT_ACT);
    tw_int(&w, sid);
    tw_invocation_end(&w);
    w.b[9] = 0xff;
    run_tw(&w, RS_ERR, &r);
    CHECK(r.handler_rc == SVCHOST_ERR_BAD_MESSAGE, "bad end offset");
    /* Truncated buffer. */
    tw_invocation_begin(&w, SEL_ACT, MT_ACT);
    tw_int(&w, sid);
    tw_invocation_end(&w);
    run_raw(w.b, w.len - 3, RS_ERR, &r);
    CHECK(r.handler_rc == SVCHOST_ERR_BAD_MESSAGE, "truncated");
    /* A forward reference. */
    tw_invocation_begin(&w, SEL_GETP, MT_GETP);
    tw_int(&w, sid);
    tw_ref(&w, 200);
    tw_bool(&w, 1);
    tw_invocation_end(&w);
    run_tw(&w, RS_GETP, &r);
    CHECK(r.handler_rc == SVCHOST_ERR_BAD_MESSAGE, "forward reference");
    /* Items after the argument array. */
    tw_invocation_begin(&w, SEL_GETP, MT_GETP);
    tw_int(&w, sid);
    tw_utf16(&w, "UserVolume");
    tw_end(&w);
    tw_null(&w);
    tw_end(&w);
    run_tw(&w, RS_GETP, &r);
    CHECK(r.handler_rc == SVCHOST_ERR_BAD_MESSAGE, "extra top-level items rejected");
    /* Reference chains: four hops resolve, five are rejected. */
    for (int hops = 1; hops <= 5; hops++) {
        uint32_t prev;
        tw_invocation_begin(&w, SEL_GETP, MT_GETP);
        tw_int(&w, sid);
        prev = tw_utf16(&w, "UserVolume");
        for (int i = 0; i < hops; i++) {
            uint32_t here = w.len;
            tw_ref(&w, prev);
            prev = here;
        }
        tw_invocation_end(&w);
        run_tw(&w, RS_GETP, &r);
        if (hops <= 4)
            CHECK(reply_is_success(&r, RS_GETP, 3), "%d-hop reference chain", hops);
        else
            CHECK(r.handler_rc == SVCHOST_ERR_BAD_MESSAGE, "5-hop chain rejected");
    }
    /* A null where the property name belongs. */
    tw_invocation_begin(&w, SEL_GETP, MT_GETP);
    tw_int(&w, sid);
    tw_null(&w);
    tw_invocation_end(&w);
    run_tw(&w, RS_GETP, &r);
    CHECK(reply_is_error(&r, RS_GETP, 3, -50), "null property name");
    /* Fewer arguments than the method type: the name is enough. */
    tw_invocation_begin(&w, SEL_GETP, MT_GETP);
    tw_int(&w, sid);
    tw_utf16(&w, "UserVolume");
    tw_end(&w);
    tw_end(&w);
    run_tw(&w, RS_GETP, &r);
    CHECK(reply_is_success(&r, RS_GETP, 3) && r.a[1].d == 1.0, "name without the bool");
    /* Long string marker with a bogus length. */
    tw_invocation_begin(&w, SEL_GETP, MT_GETP);
    tw_int(&w, sid);
    tw_u8(&w, 0x6f);
    tw_u8(&w, 0x14);
    tw_le(&w, 0x7fffffffu, 4);
    tw_invocation_end(&w);
    run_tw(&w, RS_GETP, &r);
    CHECK(r.handler_rc == SVCHOST_ERR_BAD_MESSAGE, "huge string length");
    /* Unknown marker. */
    tw_invocation_begin(&w, SEL_GETP, MT_GETP);
    tw_int(&w, sid);
    tw_u8(&w, 0x31);
    tw_invocation_end(&w);
    run_tw(&w, RS_GETP, &r);
    CHECK(r.handler_rc == SVCHOST_ERR_BAD_MESSAGE, "unknown marker 0x31");
    /* setProperties with something that is not a dictionary. */
    tw_invocation_begin(&w, SEL_SETP, MT_SETP);
    tw_int(&w, sid);
    tw_utf16(&w, "nope");
    tw_invocation_end(&w);
    run_tw(&w, RS_SETP, &r);
    CHECK(reply_is_error(&r, RS_SETP, 2, -50), "setProperties non-dict");
    /* Keys and objects of different lengths. */
    tw_invocation_begin(&w, SEL_SETP, MT_SETP);
    tw_int(&w, sid);
    tw_begin(&w, 0xd0);
    tw_ascii(&w, "$class");
    tw_ascii(&w, "NSDictionary");
    tw_ascii(&w, "NS.keys");
    tw_begin(&w, 0xa0);
    tw_utf16(&w, "AudioCategory");
    tw_utf16(&w, "AudioMode");
    tw_end(&w);
    tw_ascii(&w, "NS.objects");
    tw_begin(&w, 0xa0);
    tw_utf16(&w, "MediaPlayback");
    tw_end(&w);
    tw_end(&w);
    tw_invocation_end(&w);
    run_tw(&w, RS_SETP, &r);
    CHECK(reply_is_error(&r, RS_SETP, 2, -50), "keys/objects mismatch");
    /* Only the session and the dictionary. */
    {
        const char *keys[1] = { "AudioCategory" };
        tv_in vals[1] = { { 's', "MediaPlayback", 0, 0 } };
        uint32_t class_key;
        tw_invocation_begin(&w, SEL_SETP, MT_SETP);
        tw_int(&w, sid);
        tw_nsdict(&w, keys, vals, 1, 0);
        tw_end(&w);
        tw_end(&w);
        run_tw(&w, RS_SETP, &r);
        CHECK(reply_is_success(&r, RS_SETP, 2), "dictionary as the last argument");
        /* The dictionary's "$class" key as a back reference to an
         * earlier identical ASCII string, as Foundation uniques it. The
         * earlier string sits in the method type slot here. */
        tw_init(&w);
        tw_begin(&w, 0xa0);
        tw_ascii(&w, SEL_SETP);
        class_key = tw_ascii(&w, "$class");
        tw_begin(&w, 0xa0);
        tw_int(&w, sid);
        tw_nsdict(&w, keys, vals, 1, class_key);
        tw_bool(&w, 1);
        tw_end(&w);
        tw_end(&w);
        run_tw(&w, RS_SETP, &r);
        CHECK(reply_is_success(&r, RS_SETP, 2), "$class back reference resolved");
    }
}

/* Mutation fuzz: random byte edits and truncations of valid requests
 * must never crash, and any success reply must be well formed. */
static void test_fuzz(void) {
    tw seeds[4];
    treply r;
    uint32_t sid;
    int ok_replies = 0, rejected = 0;
    audiosession_reset();
    sid = create_session(TYPE_PRIM, 0, &r);
    {
        const char *keys[4] = { "AudioCategory", "AudioMode", "PreferredOutputSampleRate",
                                "InterruptionStyle" };
        tv_in vals[4] = { { 's', "MediaPlayback", 0, 0 }, { 's', "Default", 0, 0 },
                          { 'd', NULL, 0, 44100.0 }, { 'i', NULL, 1, 0 } };
        tw_invocation_begin(&seeds[0], SEL_SETP, MT_SETP);
        tw_int(&seeds[0], sid);
        tw_nsdict(&seeds[0], keys, vals, 4, 0);
        tw_bool(&seeds[0], 1);
        tw_int(&seeds[0], 0);
        tw_bool(&seeds[0], 0);
        tw_invocation_end(&seeds[0]);
    }
    tw_invocation_begin(&seeds[1], SEL_GETP, MT_GETP);
    tw_int(&seeds[1], sid);
    tw_utf16(&seeds[1], "MaximumNumberOfOutputChannels");
    tw_bool(&seeds[1], 1);
    tw_invocation_end(&seeds[1]);
    {
        static const char *names[3] = { "UserVolume", "AudioMode", "CurrentOutputSampleRate" };
        tw_invocation_begin(&seeds[2], SEL_GETPS, MT_GETPS);
        tw_int(&seeds[2], sid);
        tw_nsarray_of_strings(&seeds[2], names, 3);
        tw_invocation_end(&seeds[2]);
    }
    tw_invocation_begin(&seeds[3], SEL_CREATE, MT_CREATE);
    tw_int(&seeds[3], 0x61757870u);
    for (int i = 0; i < 8; i++) tw_int(&seeds[3], 0);
    tw_int(&seeds[3], 0);
    {
        uint32_t o = tw_utf16(&seeds[3], "proc");
        tw_ref(&seeds[3], o);
        tw_ref(&seeds[3], o);
    }
    tw_int(&seeds[3], 0);
    tw_invocation_end(&seeds[3]);

    srand(0x083a5);
    for (int it = 0; it < 20000; it++) {
        static uint8_t buf[8192];
        const tw *s = &seeds[it % 4];
        uint32_t len = s->len;
        int edits = 1 + rand() % 4;
        memcpy(buf, s->b, len);
        for (int e = 0; e < edits; e++) {
            uint32_t pos = 8 + (uint32_t)rand() % (len - 8);
            switch (rand() % 4) {
            case 0: buf[pos] = (uint8_t)rand(); break;
            case 1: buf[pos] ^= (uint8_t)(1u << (rand() % 8)); break;
            case 2: buf[pos] = (uint8_t)(0x80 | (rand() % 9)); break;
            default: len = pos + 1; break;
            }
        }
        run_raw(buf, len, (it & 1) ? RS_SETP : NULL, &r);
        if (r.handler_rc == 0) {
            ok_replies++;
            if (!r.ok) {
                CHECK(0, "fuzz: malformed reply at iteration %d", it);
                break;
            }
        } else if (r.handler_rc == SVCHOST_ERR_BAD_MESSAGE ||
                   r.handler_rc == SVCHOST_ERR_NO_MEMORY) {
            rejected++;
        } else {
            CHECK(0, "fuzz: unexpected rc %d at iteration %d", r.handler_rc, it);
            break;
        }
        if (audiosession_session_count() > AUDIOSESSION_MAX_SESSIONS) {
            CHECK(0, "fuzz: session count overflow");
            break;
        }
    }
    CHECK(ok_replies > 0 && rejected > 0, "fuzz mix ok=%d rejected=%d", ok_replies, rejected);
    printf("fuzz: 20000 iterations, %d replies, %d rejected\n", ok_replies, rejected);
}

/* Non-dictionary roots and NULL arguments. */
static void test_api_edges(void) {
    xw_builder b;
    xw_reader rd;
    uint8_t buf[256], rep[256];
    CHECK(audiosession_svchost_handler(NULL, NULL, NULL) == SVCHOST_ERR_BAD_MESSAGE,
          "NULL args");
    xw_builder_init(&b, buf, sizeof(buf));
    xw_array_begin(&b);
    xw_add_int64(&b, 1);
    xw_array_end(&b);
    CHECK(xw_reader_init(&rd, buf, xw_builder_len(&b), NULL, 0) == XW_OK, "array msg");
    {
        xw_builder rb;
        xw_builder_init(&rb, rep, sizeof(rep));
        CHECK(audiosession_svchost_handler(&rd, &rb, NULL) == SVCHOST_ERR_BAD_MESSAGE,
              "array root rejected");
    }
    /* Root given as a string instead of data. */
    xw_builder_init(&b, buf, sizeof(buf));
    xw_dict_begin(&b);
    xw_dict_add_string(&b, "root", "bplist17");
    xw_dict_end(&b);
    CHECK(xw_reader_init(&rd, buf, xw_builder_len(&b), NULL, 0) == XW_OK, "string root msg");
    {
        xw_builder rb;
        xw_builder_init(&rb, rep, sizeof(rep));
        CHECK(audiosession_svchost_handler(&rd, &rb, NULL) == SVCHOST_ERR_BAD_MESSAGE,
              "string root rejected");
    }
    /* Reply builder too small for the reply. */
    {
        tw w;
        static uint8_t msgbuf[2048];
        uint32_t mlen = 0;
        xw_builder rb;
        tw_invocation_begin(&w, "pingWithReply:", "v24@0:8@?16");
        tw_invocation_end(&w);
        CHECK(build_msg(msgbuf, sizeof(msgbuf), w.b, w.len, RS_STRING, &mlen) == 0, "msg");
        CHECK(xw_reader_init(&rd, msgbuf, mlen, NULL, 0) == XW_OK, "reader");
        xw_builder_init(&rb, rep, 24);
        CHECK(audiosession_svchost_handler(&rd, &rb, NULL) == SVCHOST_ERR_NO_MEMORY,
              "tiny reply buffer");
    }
    CHECK(audiosession_get_info(1, NULL) == -1, "get_info NULL");
}

/* Decode an NSArray of port dicts at offset `arr_off` in raw bplist17 `b`,
 * checking every back-reference and extracting PortType strings. */
static int decode_port_array(const uint8_t *b, uint32_t len, uint32_t arr_off,
                             char port_types[][64], int max_ports) {
    uint32_t last, olast, p;
    tscalar k, cls;
    int count = 0;
    if (td_container(b, len, arr_off, 0xd0, &last) != 0) return -1;
    p = arr_off + 9u;
    if (td_scalar(b, len, &p, &k) != 0 || strcmp(k.s, "$class") != 0) return -1;
    if (td_scalar(b, len, &p, &cls) != 0 || strcmp(cls.s, "NSArray") != 0) return -1;
    if (td_scalar(b, len, &p, &k) != 0 || strcmp(k.s, "NS.objects") != 0) return -1;
    if (td_container(b, len, p, 0xa0, &olast) != 0) return -1;
    p += 9u;
    while (p <= olast) {
        tval pd;
        if (td_value(b, len, &p, &pd) != 0 || pd.kind != T_DICT) return -1;
        if (count < max_ports) {
            port_types[count][0] = '\0';
            for (int i = 0; i < pd.nkeys; i++) {
                if (strcmp(pd.keys[i], "RouteDetailedDescription_PortType") == 0) {
                    snprintf(port_types[count], 64, "%.63s", pd.vals[i].s);
                }
            }
        }
        count++;
    }
    if (p != olast + 1u || p != last + 1u) return -1;
    return count;
}

static void test_duplex_routes_and_options(void) {
    treply r;
    uint32_t sid;
    char ports[4][64];
    audiosession_reset();
    sid = create_session(TYPE_PRIM, 0, &r);
    CHECK(sid != 0, "duplex: create primary");

    /* Input availability, gain, settable, preferred input channels, secondary hint. */
    get_prop(sid, "SystemHasAudioInputDevice", 1, &r);
    CHECK(reply_is_success(&r, RS_GETP, 3) && r.a[1].kind == T_BOOL && r.a[1].i == 1,
          "isInputAvailable == YES");
    get_prop(sid, "InputGainAvailable", 1, &r);
    CHECK(reply_is_success(&r, RS_GETP, 3) && r.a[1].kind == T_BOOL && r.a[1].i == 1,
          "isInputGainSettable == YES");
    get_prop(sid, "InputGainScalar", 1, &r);
    CHECK(reply_is_success(&r, RS_GETP, 3) && r.a[1].kind == T_REAL && r.a[1].d == 1.0,
          "default inputGain == 1.0");
    get_prop(sid, "PreferredNumberOfInputChannels", 1, &r);
    CHECK(reply_is_success(&r, RS_GETP, 3) && r.a[1].kind == T_INT && r.a[1].i == 1,
          "default preferredInputNumberOfChannels == 1");
    get_prop(sid, "SomeOtherNonAmbientAudioCategoryClientIsPlaying", 1, &r);
    CHECK(reply_is_success(&r, RS_GETP, 3) && r.a[1].kind == T_BOOL && r.a[1].i == 0,
          "secondaryAudioShouldBeSilencedHint == NO");

    /* Read-only checks on new input/route properties. */
    {
        static const char *const ro[] = {
            "SystemHasAudioInputDevice", "InputGainAvailable",
            "SomeOtherNonAmbientAudioCategoryClientIsPlaying",
            "AS_DetailedActiveAudioRoute", "SelectableInputs"
        };
        for (int i = 0; i < 5; i++) {
            const char *keys[1] = { ro[i] };
            tv_in vals[1] = { { 'b', NULL, 0, 0 } };
            set_props(sid, keys, vals, 1, &r);
            CHECK(reply_is_error(&r, RS_SETP, 2, -50), "%s read-only", ro[i]);
        }
    }

    /* setInputGain & setPreferredInputNumberOfChannels round-trip + validation. */
    {
        const char *keys[2] = { "InputGainScalar", "PreferredNumberOfInputChannels" };
        tv_in vals[2] = { { 'f', NULL, 0, 0.5 }, { 'i', NULL, 1, 0 } };
        set_props(sid, keys, vals, 2, &r);
        CHECK(reply_is_success(&r, RS_SETP, 2), "set inputGain + prefInCh ok");
        get_prop(sid, "InputGainScalar", 1, &r);
        CHECK(reply_is_success(&r, RS_GETP, 3) && r.a[1].kind == T_REAL &&
              r.a[1].d > 0.49 && r.a[1].d < 0.51, "inputGain 0.5 read back");
        vals[0].d = 1.5;
        set_props(sid, keys, vals, 1, &r);
        CHECK(reply_is_error(&r, RS_SETP, 2, -50), "inputGain > 1.0 rejected");
        vals[0].d = -0.1;
        set_props(sid, keys, vals, 1, &r);
        CHECK(reply_is_error(&r, RS_SETP, 2, -50), "inputGain < 0.0 rejected");
        vals[1].i = 2;
        set_props(sid, &keys[1], &vals[1], 1, &r);
        CHECK(reply_is_error(&r, RS_SETP, 2, -50), "prefInCh > max rejected");
        vals[1].i = 0;
        set_props(sid, &keys[1], &vals[1], 1, &r);
        CHECK(reply_is_success(&r, RS_SETP, 2), "prefInCh 0 resets to default");
        get_prop(sid, "PreferredNumberOfInputChannels", 1, &r);
        CHECK(r.a[1].kind == T_INT && r.a[1].i == 1, "prefInCh reset to 1");
    }

    /* setCategory:mode:options:error: with NSArray AllowedRouteTypes (e.g.
     * .allowBluetooth / .allowBluetoothA2DP) and OverrideRoute: nil must succeed. */
    {
        tw w;
        static const char *allowed[2] = { "BluetoothHFP", "BluetoothA2DP" };
        tw_invocation_begin(&w, SEL_SETP, MT_SETP);
        tw_int(&w, sid);
        tw_begin(&w, 0xd0);
        tw_ascii(&w, "$class");
        tw_ascii(&w, "NSMutableDictionary");
        tw_ascii(&w, "NS.keys");
        tw_begin(&w, 0xa0);
        tw_utf16(&w, "AudioCategory");
        tw_utf16(&w, "AudioMode");
        tw_utf16(&w, "AllowedRouteTypes");
        tw_utf16(&w, "OverrideRoute");
        tw_end(&w);
        tw_ascii(&w, "NS.objects");
        tw_begin(&w, 0xa0);
        tw_utf16(&w, "PlayAndRecord");
        tw_utf16(&w, "VoiceChat");
        tw_nsarray_of_strings(&w, allowed, 2);
        tw_null(&w);
        tw_end(&w);
        tw_end(&w);
        tw_bool(&w, 1);
        tw_int(&w, 0);
        tw_bool(&w, 0);
        tw_invocation_end(&w);
        run_tw(&w, RS_SETP, &r);
        CHECK(reply_is_success(&r, RS_SETP, 2),
              "setCategory PlayAndRecord with AllowedRouteTypes array + nil OverrideRoute");
    }

    /* currentRoute (AS_DetailedActiveAudioRoute) under PlayAndRecord -> Speaker + BuiltInMic. */
    get_prop(sid, "AS_DetailedActiveAudioRoute", 0, &r);
    CHECK(reply_is_success(&r, RS_GETP, 3) && r.a[1].kind == T_DICT && r.a[1].nkeys == 2,
          "currentRoute PlayAndRecord dict (len=%u)", r.len);
    CHECK(strcmp(r.a[1].keys[0], "RouteDetailedDescription_Outputs") == 0 &&
          strcmp(r.a[1].keys[1], "RouteDetailedDescription_Inputs") == 0,
          "currentRoute keys");
    CHECK(decode_port_array(r.raw, r.len, (uint32_t)r.a[1].vals[0].i, ports, 4) == 1 &&
          strcmp(ports[0], "Speaker") == 0, "PlayAndRecord output = Speaker");
    CHECK(decode_port_array(r.raw, r.len, (uint32_t)r.a[1].vals[1].i, ports, 4) == 1 &&
          strcmp(ports[0], "MicrophoneBuiltIn") == 0, "PlayAndRecord input = MicrophoneBuiltIn");

    /* currentRoute under MediaPlayback -> Speaker only, 0 inputs. */
    set_category(sid, "MediaPlayback", "Default", &r);
    CHECK(reply_is_success(&r, RS_SETP, 2), "set MediaPlayback");
    get_prop(sid, "AS_DetailedActiveAudioRoute", 0, &r);
    CHECK(reply_is_success(&r, RS_GETP, 3) && r.a[1].kind == T_DICT, "currentRoute Playback");
    CHECK(decode_port_array(r.raw, r.len, (uint32_t)r.a[1].vals[0].i, ports, 4) == 1 &&
          strcmp(ports[0], "Speaker") == 0, "Playback output = Speaker");
    CHECK(decode_port_array(r.raw, r.len, (uint32_t)r.a[1].vals[1].i, ports, 4) == 0,
          "Playback inputs empty");

    /* currentRoute under Record -> 0 outputs, 1 input. */
    set_category(sid, "Record", "Default", &r);
    CHECK(reply_is_success(&r, RS_SETP, 2), "set Record");
    get_prop(sid, "AS_DetailedActiveAudioRoute", 0, &r);
    CHECK(reply_is_success(&r, RS_GETP, 3) && r.a[1].kind == T_DICT, "currentRoute Record");
    CHECK(decode_port_array(r.raw, r.len, (uint32_t)r.a[1].vals[0].i, ports, 4) == 0,
          "Record outputs empty");
    CHECK(decode_port_array(r.raw, r.len, (uint32_t)r.a[1].vals[1].i, ports, 4) == 1 &&
          strcmp(ports[0], "MicrophoneBuiltIn") == 0, "Record input = MicrophoneBuiltIn");

    /* availableInputs (SelectableInputs) -> [ BuiltInMic ]. */
    get_prop(sid, "SelectableInputs", 1, &r);
    CHECK(reply_is_success(&r, RS_GETP, 3) && r.a[1].kind == T_OTHER, "availableInputs array");
    CHECK(decode_port_array(r.raw, r.len, (uint32_t)r.a[1].i, ports, 4) == 1 &&
          strcmp(ports[0], "MicrophoneBuiltIn") == 0, "availableInputs[0] = MicrophoneBuiltIn");

    /* OverrideRoute string round-trip + clear with nil. */
    {
        const char *keys[1] = { "OverrideRoute" };
        tv_in vals[1] = { { 's', "Speaker", 0, 0 } };
        set_props(sid, keys, vals, 1, &r);
        CHECK(reply_is_success(&r, RS_SETP, 2), "OverrideRoute Speaker ok");
        get_prop(sid, "OverrideRoute", 1, &r);
        CHECK(reply_is_success(&r, RS_GETP, 3) && r.a[1].kind == T_STR &&
              strcmp(r.a[1].s, "Speaker") == 0, "OverrideRoute read back");
        vals[0].kind = 's';
        vals[0].s = "";
        set_props(sid, keys, vals, 1, &r);
        CHECK(reply_is_success(&r, RS_SETP, 2), "OverrideRoute clear ok");
        get_prop(sid, "OverrideRoute", 1, &r);
        CHECK(reply_is_success(&r, RS_GETP, 3) && r.a[1].kind == T_NULL, "OverrideRoute cleared");
    }
}

int main(void) {
    unsetenv(AUDIOSESSION_ENV_TRACE);
    test_trace_child();
    test_init();
    test_golden_bytes();
    test_create_sessions();
    test_category_and_activation();
    test_properties();
    test_duplex_routes_and_options();
    test_other_selectors();
    test_malformed();
    test_api_edges();
    test_fuzz();
    audiosession_reset();
    if (g_failures == 0) {
        printf("audiosession_test: PASS (%d checks)\n", g_checks);
        return 0;
    }
    printf("audiosession_test: FAIL (%d/%d checks failed)\n", g_failures, g_checks);
    return 1;
}
