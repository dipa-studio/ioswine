/* Security.framework's 23G90 SecItem protocol. DER values borrow bytes from
 * the request or the current disk snapshot until the transaction completes. */
#include "secitem.h"
#include "secitem_store.h"
#include "svchost.h"
#include "pasteboard_bridge.h" /* strict UTF-8 validation */

void *memcpy(void *, const void *, size_t);
int memcmp(const void *, const void *, size_t);
void *memset(void *, int, size_t);

#if defined(__APPLE__)
extern const char *lsd_main_bundle_id(void);
extern int lsd_csops_self(int pid, uint32_t ops, void *useraddr, size_t usersize,
                          const void *token, int *err_out);
#else
__attribute__((weak)) extern const char *lsd_main_bundle_id(void);
__attribute__((weak)) extern int lsd_csops_self(int pid, uint32_t ops, void *useraddr,
                                                size_t usersize, const void *token,
                                                int *err_out);
#endif

enum { ADD, COPY, UPDATE, DELETE };
enum { BOOL = 1, INT = 2, DATA = 4, STRING = 12, SEQ = 48, SET = 49 };
enum { GENP = 1, INET = 2, CERT = 4, KEYS = 8, IDNT = 16, ANY = 31 };

/* Columns precede the request-only fields. 'primary' is a mask of the
 * classes for which this column participates in duplicate detection. */
static const struct { const char *name; int tag, classes, primary; } fields[] = {
    {"class", STRING, ANY, ANY}, {"agrp", STRING, ANY, ANY},
    {"v_Data", DATA, ANY, 0}, {"labl", STRING, ANY, 0}, {"pdmn", STRING, ANY, 0},
    {"acct", STRING, GENP|INET, GENP|INET}, {"svce", STRING, GENP, GENP},
    {"gena", DATA, GENP, 0}, {"srvr", STRING, INET, INET}, {"port", INT, INET, INET},
    {"path", STRING, INET, INET}, {"sdmn", STRING, INET, INET},
    {"ptcl", STRING, INET, INET}, {"atyp", STRING, INET, INET},
    {"desc", STRING, ANY, 0}, {"icmt", STRING, ANY, 0},
    {"issr", DATA, CERT|IDNT, CERT|IDNT}, {"slnr", DATA, CERT|IDNT, CERT|IDNT},
    {"subj", DATA, CERT|IDNT, 0}, {"skid", DATA, CERT|IDNT, 0},
    {"pkhh", DATA, CERT|IDNT, 0}, {"ctyp", INT, CERT|IDNT, CERT|IDNT},
    {"cenc", INT, CERT|IDNT, 0}, {"atag", DATA, KEYS|IDNT, KEYS|IDNT},
    {"klbl", DATA, KEYS|IDNT, KEYS|IDNT}, {"kcls", STRING, KEYS|IDNT, KEYS|IDNT},
    {"type", STRING, KEYS|IDNT, KEYS|IDNT}, {"bsiz", INT, KEYS|IDNT, KEYS|IDNT},
    {"esiz", INT, KEYS|IDNT, KEYS|IDNT}, {"perm", BOOL, KEYS|IDNT, 0},
    {"priv", BOOL, KEYS|IDNT, 0}, {"sens", BOOL, KEYS|IDNT, 0},
    {"extr", BOOL, KEYS|IDNT, 0}, {"encr", BOOL, KEYS|IDNT, 0},
    {"decr", BOOL, KEYS|IDNT, 0}, {"sign", BOOL, KEYS|IDNT, 0},
    {"vrfy", BOOL, KEYS|IDNT, 0}, {"drve", BOOL, KEYS|IDNT, 0},
    {"wrap", BOOL, KEYS|IDNT, 0}, {"unwp", BOOL, KEYS|IDNT, 0},
    {"sync", BOOL, ANY, 0}, {"nleg", BOOL, ANY, 0},
    {"r_PersistentRef", BOOL, ANY, 0}, {"r_Data", BOOL, ANY, 0},
    {"r_Attributes", BOOL, ANY, 0}, {"m_Limit", STRING, ANY, 0}
};
enum { FIELD_COUNT = sizeof(fields)/sizeof(fields[0]), F_CLASS = 0, F_DATA = 2, F_ACCESSIBLE = 4,
       F_LABEL = 3, F_ACCOUNT = 5, F_SERVICE = 6, F_GENERIC = 7,
       F_LIMIT = FIELD_COUNT - 1, F_ATTRIBUTES = F_LIMIT - 1, F_RETURN_DATA = F_ATTRIBUTES - 1,
       F_RETURN_PERSISTENT = F_RETURN_DATA - 1, F_USE_DP = F_RETURN_PERSISTENT - 1,
       COLUMNS = F_USE_DP, F_SYNC = COLUMNS - 1 };

struct span { const uint8_t *p; size_t n; };
struct field { struct span pair, value; int tag; };
struct item { struct field field[FIELD_COUNT]; };
struct output { uint8_t *bytes; size_t len, cap; };
enum { MAX_ITEMS = 128, INLINE_CAP = SECITEM_INLINE_DATA_MAX, FILE_HEADER = 12,
       MAX_AGRP = 255, MAX_AGRP_DER = 16 + MAX_AGRP,
       /* A sequence of updates can replace every column with a pair from
        * a separate request. Bound disk input by what we can actually write. */
       MAX_SNAPSHOT = FILE_HEADER + MAX_ITEMS * (COLUMNS * INLINE_CAP + 6) };
struct transaction {
    struct item items[MAX_ITEMS];
    size_t count;
    uint8_t *input;
    uint8_t result[INLINE_CAP + 6];
    uint8_t default_agrp_der[MAX_AGRP_DER];
    struct field default_agrp;
};
static const uint8_t magic[8] = {'I','W','K','C',0,0,0,1};

static int text_is(struct span s, const char *text) {
    size_t i = 0;
    while (i < s.n && text[i] && (uint8_t)text[i] == s.p[i]) ++i;
    return i == s.n && text[i] == 0;
}

static int named(const char *key, const char *name) {
    while (*key && *key == *name) { ++key; ++name; }
    return *key == *name;
}

static size_t header(uint8_t buf[6], int tag, size_t n) {
    buf[0] = tag;
    if (n < 128) { buf[1] = (uint8_t)n; return 2; }
    unsigned octets = 0;
    for (size_t v = n; v; v >>= 8) ++octets;
    buf[1] = 128 + octets;
    for (unsigned i = 0; i < octets; ++i) buf[1 + octets - i] = (uint8_t)(n >> (8*i));
    return 2 + octets;
}

/* ------------------------------------------------------------------ */
/* Entitlement-driven default kSecAttrAccessGroup (agrp) resolution.  */
/* ------------------------------------------------------------------ */

static size_t cstr_len(const char *s, size_t cap) {
    size_t n = 0;
    if (!s) return 0;
    while (n < cap && s[n]) ++n;
    return n;
}

static void xml_skip_misc(const uint8_t **pp, const uint8_t *end) {
    const uint8_t *p = *pp;
    for (;;) {
        while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) ++p;
        if (end - p >= 4 && p[0] == '<' && p[1] == '!' && p[2] == '-' && p[3] == '-') {
            p += 4;
            while (end - p >= 3 && !(p[0] == '-' && p[1] == '-' && p[2] == '>')) ++p;
            p = (end - p >= 3) ? p + 3 : end;
            continue;
        }
        if (end - p >= 2 && p[0] == '<' && (p[1] == '?' || p[1] == '!')) {
            p += 2;
            while (p < end && *p != '>') ++p;
            if (p < end) ++p;
            continue;
        }
        break;
    }
    *pp = p;
}

static int xml_next_tag(const uint8_t **pp, const uint8_t *end,
                        char *name, size_t cap, int *is_close, int *self_close) {
    const uint8_t *p = *pp;
    *is_close = 0;
    *self_close = 0;
    if (p >= end || *p != '<') return 0;
    ++p;
    if (p < end && *p == '/') { *is_close = 1; ++p; }
    size_t n = 0;
    while (p < end && ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
                       (*p >= '0' && *p <= '9') || *p == '_' || *p == '-' || *p == ':')) {
        if (n + 1 < cap) name[n++] = (char)*p;
        ++p;
    }
    if (!n) return 0;
    name[n] = '\0';
    while (p < end && *p != '>') {
        if (*p == '"' || *p == '\'') {
            uint8_t q = *p++;
            while (p < end && *p != q) ++p;
            if (p < end) ++p;
            continue;
        }
        if (*p == '/' && p + 1 < end && p[1] == '>') {
            *self_close = 1;
            *pp = p + 2;
            return 1;
        }
        ++p;
    }
    if (p >= end) return 0;
    *pp = p + 1;
    return 1;
}

static int xml_read_text(const uint8_t **pp, const uint8_t *end,
                         const char *expected_close, char *out, size_t cap, size_t *out_len) {
    const uint8_t *p = *pp;
    size_t n = 0;
    int overflow = 0;
    while (p < end && *p != '<') {
        uint8_t c = *p++;
        if (c == '&') {
            const uint8_t *semi = p;
            while (semi < end && *semi != ';' && (size_t)(semi - p) < 8) ++semi;
            if (semi >= end || *semi != ';') return 0;
            struct span ent = {p, (size_t)(semi - p)};
            if (text_is(ent, "amp")) c = '&';
            else if (text_is(ent, "lt")) c = '<';
            else if (text_is(ent, "gt")) c = '>';
            else if (text_is(ent, "quot")) c = '"';
            else if (text_is(ent, "apos")) c = '\'';
            else return 0;
            p = semi + 1;
        }
        if (n + 1 < cap) out[n++] = (char)c;
        else overflow = 1;
    }
    out[n] = '\0';
    char close_name[16];
    int is_close = 0, self_close = 0;
    if (!xml_next_tag(&p, end, close_name, sizeof(close_name), &is_close, &self_close) ||
        !is_close || !named(close_name, expected_close)) return 0;
    *pp = p;
    if (overflow) return 0;
    *out_len = n;
    return 1;
}

static int has_wildcard(const char *s, size_t n) {
    for (size_t i = 0; i < n; ++i) if (s[i] == '*') return 1;
    return 0;
}

/* Parse signed XML entitlements for the default access group (same precedence
 * as iOS securityd: first concrete keychain-access-groups entry, else
 * application-identifier, else <teamID>.<bundleID>, else bundleID). */
static size_t parse_entitlements_default_agrp(const uint8_t *xml, size_t len,
                                              const char *bundle_id,
                                              char out[MAX_AGRP + 1]) {
    char kag_first[MAX_AGRP + 1], kag_team[MAX_AGRP + 1];
    char app_id[MAX_AGRP + 1], team_id[MAX_AGRP + 1];
    kag_first[0] = kag_team[0] = app_id[0] = team_id[0] = '\0';
    size_t kag_len = 0, kag_team_len = 0, app_len = 0, team_len = 0;

    const uint8_t *p = xml, *end = xml + len;
    if (len >= 3 && p[0] == 0xef && p[1] == 0xbb && p[2] == 0xbf) p += 3;
    unsigned dict_depth = 0;
    while (p < end) {
        xml_skip_misc(&p, end);
        if (p >= end) break;
        if (*p != '<') {
            while (p < end && *p != '<') ++p;
            continue;
        }
        char tag[24];
        int is_close = 0, self_close = 0;
        if (!xml_next_tag(&p, end, tag, sizeof(tag), &is_close, &self_close)) break;
        if (named(tag, "dict")) {
            if (!self_close) {
                if (is_close) { if (dict_depth) --dict_depth; }
                else ++dict_depth;
            }
            continue;
        }
        if (dict_depth != 1 || is_close || self_close || !named(tag, "key")) continue;
        char key[64];
        size_t klen = 0;
        if (!xml_read_text(&p, end, "key", key, sizeof(key), &klen)) continue;
        int want_kag = named(key, "keychain-access-groups");
        int want_app = named(key, "application-identifier");
        int want_team = named(key, "com.apple.developer.team-identifier");
        if (!want_kag && !want_app && !want_team) continue;

        xml_skip_misc(&p, end);
        if (p >= end || *p != '<') continue;
        char vtag[24];
        if (!xml_next_tag(&p, end, vtag, sizeof(vtag), &is_close, &self_close)) break;
        if (is_close) continue;
        if (named(vtag, "dict")) {
            if (!self_close) ++dict_depth;
            continue;
        }
        if (self_close) continue;

        if (want_kag && named(vtag, "array")) {
            unsigned arr_depth = 1;
            while (p < end && arr_depth) {
                xml_skip_misc(&p, end);
                if (p >= end) break;
                if (*p != '<') { while (p < end && *p != '<') ++p; continue; }
                char itag[24];
                if (!xml_next_tag(&p, end, itag, sizeof(itag), &is_close, &self_close)) break;
                if (named(itag, "array")) {
                    if (!self_close) arr_depth = is_close ? arr_depth - 1 : arr_depth + 1;
                    continue;
                }
                if (arr_depth == 1 && !is_close && !self_close && named(itag, "string")) {
                    char s[MAX_AGRP + 1];
                    size_t slen = 0;
                    if (!xml_read_text(&p, end, "string", s, sizeof(s), &slen) || !slen) continue;
                    if (!iwpb_utf8_valid((const uint8_t *)s, slen)) continue;
                    if (!has_wildcard(s, slen)) {
                        if (!kag_len) {
                            memcpy(kag_first, s, slen + 1);
                            kag_len = slen;
                        }
                    } else if (!kag_team_len && slen >= 3 && s[slen - 1] == '*' && s[slen - 2] == '.') {
                        /* Extract <TeamID> prefix before first '.' from "<TeamID>.*" or "<TeamID>.com.foo.*". */
                        size_t dot = 0;
                        while (dot < slen && s[dot] != '.') ++dot;
                        if (dot > 0 && dot < slen && !has_wildcard(s, dot)) {
                            memcpy(kag_team, s, dot);
                            kag_team[dot] = '\0';
                            kag_team_len = dot;
                        }
                    }
                }
            }
        } else if ((want_app || want_team) && named(vtag, "string")) {
            char s[MAX_AGRP + 1];
            size_t slen = 0;
            if (!xml_read_text(&p, end, "string", s, sizeof(s), &slen) || !slen) continue;
            if (!iwpb_utf8_valid((const uint8_t *)s, slen) || has_wildcard(s, slen)) continue;
            if (want_app && !app_len) {
                memcpy(app_id, s, slen + 1);
                app_len = slen;
            } else if (want_team && !team_len) {
                memcpy(team_id, s, slen + 1);
                team_len = slen;
            }
        }
    }

    if (kag_len) { memcpy(out, kag_first, kag_len + 1); return kag_len; }
    if (app_len) { memcpy(out, app_id, app_len + 1); return app_len; }
    size_t blen = cstr_len(bundle_id, MAX_AGRP + 1);
    if (blen && blen <= MAX_AGRP && iwpb_utf8_valid((const uint8_t *)bundle_id, blen)) {
        const char *pfx = team_len ? team_id : (kag_team_len ? kag_team : NULL);
        size_t plen = team_len ? team_len : kag_team_len;
        if (pfx && plen + 1 + blen <= MAX_AGRP) {
            memcpy(out, pfx, plen);
            out[plen] = '.';
            memcpy(out + plen + 1, bundle_id, blen + 1);
            return plen + 1 + blen;
        }
        memcpy(out, bundle_id, blen + 1);
        return blen;
    }
    return 0;
}

static void encode_agrp_field(uint8_t buf[MAX_AGRP_DER], const char *agrp, size_t n, struct field *out) {
    if (!agrp || !n || n > MAX_AGRP || !iwpb_utf8_valid((const uint8_t *)agrp, n)) return;
    static const uint8_t key_der[6] = {STRING, 4, 'a', 'g', 'r', 'p'};
    uint8_t vh[6], sh[6];
    size_t vh_len = header(vh, STRING, n);
    size_t seq_body = sizeof(key_der) + vh_len + n;
    size_t sh_len = header(sh, SEQ, seq_body);
    size_t total = sh_len + seq_body;
    if (total > MAX_AGRP_DER) return;
    size_t pos = 0;
    memcpy(buf + pos, sh, sh_len); pos += sh_len;
    memcpy(buf + pos, key_der, sizeof(key_der)); pos += sizeof(key_der);
    memcpy(buf + pos, vh, vh_len); pos += vh_len;
    const uint8_t *val_p = buf + pos;
    memcpy(buf + pos, agrp, n); pos += n;
    out->pair = (struct span){buf, pos};
    out->value = (struct span){val_p, n};
    out->tag = STRING;
}

static void resolve_default_agrp(struct transaction *tx) {
    const char *bundle_id = NULL;
#if defined(__APPLE__)
    bundle_id = lsd_main_bundle_id();
#else
    if (lsd_main_bundle_id) bundle_id = lsd_main_bundle_id();
#endif
    char agrp[MAX_AGRP + 1];
    size_t agrp_len = 0;
    int have_csops = 0;
#if defined(__APPLE__)
    have_csops = 1;
#else
    have_csops = (lsd_csops_self != NULL);
#endif
    if (have_csops) {
        uint8_t hdr[8];
        int err = 0;
        if (lsd_csops_self(0, 7u /* CS_OPS_ENTITLEMENTS_BLOB */, hdr, sizeof(hdr), NULL, &err) &&
            (err == 0 || err == 34 /* ERANGE */)) {
            uint32_t m = ((uint32_t)hdr[0] << 24) | ((uint32_t)hdr[1] << 16) |
                         ((uint32_t)hdr[2] << 8) | hdr[3];
            uint32_t blen = ((uint32_t)hdr[4] << 24) | ((uint32_t)hdr[5] << 16) |
                            ((uint32_t)hdr[6] << 8) | hdr[7];
            if (m == 0xfade7171u && blen > 8u && blen <= 65536u) {
                uint8_t *blob = secitem_alloc(blen);
                if (blob) {
                    err = 0;
                    if (lsd_csops_self(0, 7u, blob, blen, NULL, &err) && err == 0) {
                        agrp_len = parse_entitlements_default_agrp(blob + 8, blen - 8, bundle_id, agrp);
                    }
                    secitem_free(blob, blen);
                }
            }
        }
    }
    if (!agrp_len && bundle_id) {
        size_t blen = cstr_len(bundle_id, MAX_AGRP + 1);
        if (blen && blen <= MAX_AGRP && iwpb_utf8_valid((const uint8_t *)bundle_id, blen)) {
            memcpy(agrp, bundle_id, blen + 1);
            agrp_len = blen;
        }
    }
    if (agrp_len) encode_agrp_field(tx->default_agrp_der, agrp, agrp_len, &tx->default_agrp);
}

/* Strict definite lengths and exactly one object at each dictionary key
 * and value boundary. Never derive an end pointer from an unchecked length. */
static int take(struct span *in, int tag, struct span *body) {
    if (in->n < 2 || in->p[0] != tag) return 0;
    size_t h = 2, len = in->p[1];
    if (len >= 128) {
        size_t octets = len - 128;
        if (!octets || octets > 4 || octets > in->n - h || !in->p[h]) return 0;
        len = 0;
        while (octets--) len = (len << 8) | in->p[h++];
        if (len < 128) return 0;
    }
    if (len > in->n - h) return 0;
    *body = (struct span){in->p + h, len};
    in->p += h + len;
    in->n -= h + len;
    return 1;
}

static int parse_item(struct span *in, struct item *out) {
    struct span set;
    if (!take(in, SET, &set)) return 0;
    while (set.n) {
        struct span pair = set, seq, key, value;
        if (!take(&set, SEQ, &seq) || !take(&seq, STRING, &key)) return 0;
        int f = 0;
        while (f < FIELD_COUNT && !text_is(key, fields[f].name)) ++f;
        if (f == FIELD_COUNT || out->field[f].pair.p || !seq.n) return 0;
        int tag = fields[f].tag;
        if (f == F_SYNC && seq.p[0] == STRING) tag = STRING; /* kSecAttrSynchronizableAny */
        if (f == F_LIMIT && seq.p[0] == INT) tag = INT;
        /* Blob columns accept strings or bytes (Ookla sends NSData for
         * service). Access group is a string column, not a blob. */
        if ((f == F_ACCOUNT || f == F_SERVICE || f == F_LABEL || f == F_GENERIC) &&
            (seq.p[0] == DATA || seq.p[0] == STRING)) tag = seq.p[0];
        if (!take(&seq, tag, &value) || seq.n) return 0;
        if (f == F_SYNC && tag == STRING && !text_is(value, "syna")) return 0;
        switch (tag) {
        case STRING: if (!iwpb_utf8_valid(value.p, value.n)) return 0; break;
        case BOOL: if (value.n != 1 || (value.p[0] != 0 && value.p[0] != 1 && value.p[0] != 255)) return 0; break;
        case INT:
            if (!value.n || value.n > 8 || (value.n > 1 &&
                ((!value.p[0] && !(value.p[1] & 128)) || (value.p[0] == 255 && (value.p[1] & 128))))) return 0;
            break;
        }
        pair.n -= set.n;
        out->field[f] = (struct field){pair, value, tag};
    }
    return 1;
}

static int class_of(const struct item *it) {
    static const char *const classes[] = {"genp", "inet", "cert", "keys", "idnt"};
    for (unsigned i = 0; i < sizeof(classes)/sizeof(classes[0]); ++i)
        if (text_is(it->field[F_CLASS].value, classes[i])) return 1 << i;
    return 0;
}

static int flag(const struct item *it, int f) {
    return it->field[f].value.p && it->field[f].value.p[0];
}

static int valid_fields(const struct item *it, int cls, int end, int search) {
    if (!cls) return 0;
    for (int f = 0; f < FIELD_COUNT; ++f) {
        if (!it->field[f].pair.p) continue;
        if (f >= end || !(fields[f].classes & cls)) return 0;
        /* No iCloud/protected keybag backend. Do not silently downgrade an
         * explicit request for sync, passcode-only storage, or an ACL. */
        if (f == F_SYNC && flag(it, f) && !search) return 0;
        if (f == F_RETURN_PERSISTENT && flag(it, f)) return 0; /* no durable row IDs */
        if (f == F_ACCESSIBLE && text_is(it->field[f].value, "akpu")) return 0;
    }
    return 1;
}

static int same_value(const struct field *a, const struct field *b, int f) {
    if (!a->pair.p || !b->pair.p) {
        if (a->pair.p == b->pair.p) return 1;
        /* Password table keys default missing account/service/path to an
         * empty value and missing port to zero. They are the same item. */
        if (f <= F_DATA || !(fields[f].primary & (GENP|INET))) return 0;
        struct span v = a->pair.p ? a->value : b->value;
        return !v.n || (fields[f].tag == INT && v.n == 1 && !v.p[0]);
    }
    if (fields[f].tag == BOOL) return !a->value.p[0] == !b->value.p[0];
    return a->value.n == b->value.n && !memcmp(a->value.p, b->value.p, a->value.n);
}

/* Items stored without kSecAttrAccessGroup belong to the app's default
 * group (from signed entitlements or bundle ID). When known, default-group
 * items stay distinct from explicit shared groups (e.g. <TeamID>.com.facebook.*
 * or group.*) while still matching default-group queries and legacy rows.
 * Two different explicit groups always stay distinct, and different apps are
 * strictly isolated in separate container databases. */
enum { F_GROUP = 1 };

static const struct field *effective_group(const struct item *it, const struct field *def_grp) {
    if (it->field[F_GROUP].pair.p && it->field[F_GROUP].value.n) return &it->field[F_GROUP];
    return (def_grp && def_grp->pair.p) ? def_grp : NULL;
}

static int group_matches(const struct item *it, const struct item *query, const struct field *def_grp) {
    if (!query->field[F_GROUP].pair.p || !query->field[F_GROUP].value.n) return 1;
    struct span qv = query->field[F_GROUP].value;
    const struct field *eff = effective_group(it, def_grp);
    if (qv.p[qv.n - 1] == '*') {
        if (qv.n == 1 || !eff) return 1;
        size_t plen = qv.n - 1;
        return eff->value.n >= plen && !memcmp(eff->value.p, qv.p, plen);
    }
    if (!eff) return 1; /* legacy ungrouped row when default group is unknown */
    return eff->value.n == qv.n && !memcmp(eff->value.p, qv.p, qv.n);
}

static int matches(const struct item *it, const struct item *query, const struct field *def_grp) {
    for (int i = 0; i < COLUMNS; ++i) {
        if (!query->field[i].pair.p) continue;
        if (i == F_GROUP) {
            if (!group_matches(it, query, def_grp)) return 0;
            continue;
        }
        if (i == F_SYNC) {
            if (query->field[i].tag == BOOL && flag(query, i)) return 0; /* no synced rows */
            continue;
        }
        if (!same_value(&it->field[i], &query->field[i], i)) return 0;
    }
    return 1;
}

static int same_primary_in(const struct item *a, const struct item *b,
                           int group_default, const struct field *def_grp) {
    int cls = class_of(a), has_metadata_key = 0;
    for (int f = 0; f < COLUMNS; ++f) {
        if (!(fields[f].primary & cls)) continue;
        if (f == F_GROUP && group_default) {
            const struct field *ga = effective_group(a, def_grp);
            const struct field *gb = effective_group(b, def_grp);
            if (!ga || !gb) continue;
            if (!same_value(ga, gb, F_GROUP)) return 0;
            continue;
        }
        if (f > F_DATA && a->field[f].pair.p) has_metadata_key = 1;
        if (!same_value(&a->field[f], &b->field[f], f)) return 0;
    }
    /* No derived issuer/hash for a metadata-only certificate or key. Use
     * the application-supplied bytes when there are no identifying fields. */
    if ((cls & (CERT|IDNT|KEYS)) && !has_metadata_key)
        return same_value(&a->field[F_DATA], &b->field[F_DATA], F_DATA);
    return 1;
}

/* Stored files keep the strict on-disk key so existing databases with both
 * a default-group and an explicit-group row still load. */
static int same_primary(const struct item *a, const struct item *b) {
    return same_primary_in(a, b, 0, NULL);
}

static int unique(const struct transaction *tx) {
    for (size_t i = 1; i < tx->count; ++i)
        for (size_t j = 0; j < i; ++j)
            if (same_primary(&tx->items[i], &tx->items[j])) return 0;
    return 1;
}

static uint32_t checksum(const uint8_t *p, size_t n) {
    uint32_t crc = UINT32_MAX;
    while (n--) {
        crc ^= *p++;
        for (int bit = 0; bit < 8; ++bit) crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1)));
    }
    return ~crc;
}

static int read_items(struct transaction *tx, size_t len) {
    if (!len) return 0; /* ENOENT only */
    if (len < FILE_HEADER || memcmp(tx->input, magic, sizeof(magic))) return KC_DECODE;
    struct span entries = {tx->input + FILE_HEADER, len - FILE_HEADER};
    uint32_t crc = checksum(entries.p, entries.n);
    for (int i = 0; i < 4; ++i) if (tx->input[8+i] != (uint8_t)(crc >> (8*i))) return KC_DECODE;
    while (entries.n) {
        if (tx->count == MAX_ITEMS) return KC_DECODE;
        struct item *it = &tx->items[tx->count++];
        if (!parse_item(&entries, it) || !valid_fields(it, class_of(it), COLUMNS, 0)) return KC_DECODE;
    }
    return unique(tx) ? 0 : KC_DECODE;
}

static int append(struct output *out, const void *p, size_t n) {
    if (n > out->cap - out->len) return 0;
    memcpy(out->bytes + out->len, p, n);
    out->len += n;
    return 1;
}

static int compare(struct span a, struct span b) {
    int cmp = memcmp(a.p, b.p, a.n < b.n ? a.n : b.n);
    return cmp ? cmp : (a.n > b.n) - (a.n < b.n);
}

/* DER SET OF sorts the complete encoded SEQUENCEs, not their key names. */
static int write_item(struct output *out, const struct item *it, int include_data) {
    struct span sorted[COLUMNS];
    size_t count = 0, total = 0;
    for (int f = 0; f < COLUMNS; ++f) {
        struct span pair = it->field[f].pair;
        if (!pair.p || (f == F_DATA && !include_data)) continue;
        size_t i = count++;
        while (i && compare(sorted[i-1], pair) > 0) { sorted[i] = sorted[i-1]; --i; }
        sorted[i] = pair;
        total += pair.n;
    }
    uint8_t h[6];
    size_t n = header(h, SET, total);
    if (!append(out, h, n)) return 0;
    for (size_t i = 0; i < count; ++i) if (!append(out, sorted[i].p, sorted[i].n)) return 0;
    return 1;
}

static int save_items(struct transaction *tx, int dir) {
    size_t capacity = FILE_HEADER;
    for (size_t i = 0; i < tx->count; ++i) {
        size_t body = 0;
        for (int f = 0; f < COLUMNS; ++f) body += tx->items[i].field[f].pair.n;
        if (body > MAX_SNAPSHOT) return KC_ALLOCATE;
        uint8_t h[6];
        size_t row = body + header(h, SET, body);
        if (row > MAX_SNAPSHOT - capacity) return KC_ALLOCATE;
        capacity += row;
    }
    struct output out = {secitem_alloc(capacity), FILE_HEADER, capacity};
    if (!out.bytes) return KC_ALLOCATE;
    memcpy(out.bytes, magic, sizeof(magic));
    for (size_t i = 0; i < tx->count; ++i) {
        if (!write_item(&out, &tx->items[i], 1)) {
            secitem_free(out.bytes, out.cap);
            return KC_ALLOCATE;
        }
    }
    uint32_t crc = checksum(out.bytes + FILE_HEADER, out.len - FILE_HEADER);
    for (int i = 0; i < 4; ++i) out.bytes[8+i] = (uint8_t)(crc >> (i*8));
    int rc = secitem_store_save(dir, out.bytes, out.len);
    secitem_free(out.bytes, out.cap);
    return rc;
}

static int write_result(struct output *out, const struct item *it, const struct item *query,
                        const struct field *def_grp) {
    if (flag(query, F_ATTRIBUTES)) {
        if (!it->field[F_GROUP].pair.p && def_grp && def_grp->pair.p) {
            struct item view = *it;
            view.field[F_GROUP] = *def_grp;
            return write_item(out, &view, flag(query, F_RETURN_DATA));
        }
        return write_item(out, it, flag(query, F_RETURN_DATA));
    }
    if (!flag(query, F_RETURN_DATA)) return 1;
    struct span val = it->field[F_DATA].value;
    uint8_t h[6];
    size_t n = header(h, DATA, val.n);
    return append(out, h, n) && (!val.n || append(out, val.p, val.n));
}

static int match_limit(const struct field *field, size_t *limit) {
    struct span val = field->value;
    if (!field->pair.p || text_is(val, "m_LimitOne")) { *limit = 1; return 1; }
    if (text_is(val, "m_LimitAll")) { *limit = MAX_ITEMS; return 1; }
    if (field->tag != INT || (val.p[0] & 128)) return 0;
    uint64_t n = 0;
    for (size_t i = 0; i < val.n; ++i) n = (n << 8) | val.p[i];
    *limit = n > MAX_ITEMS ? MAX_ITEMS : (size_t)n;
    return 1;
}

static int perform(struct transaction *tx, unsigned op, const struct item *query,
                   const struct item *changes, size_t limit, xw_builder *reply, int dir) {
    struct item q = *query, ch = *changes;
    const struct field *def_grp = tx->default_agrp.pair.p ? &tx->default_agrp : NULL;
    if (q.field[F_GROUP].pair.p && !q.field[F_GROUP].value.n)
        memset(&q.field[F_GROUP], 0, sizeof(q.field[F_GROUP]));
    if (op == ADD && !q.field[F_GROUP].pair.p && def_grp)
        q.field[F_GROUP] = *def_grp;
    if (op == UPDATE && ch.field[F_GROUP].pair.p && !ch.field[F_GROUP].value.n) {
        if (def_grp) ch.field[F_GROUP] = *def_grp;
        else memset(&ch.field[F_GROUP], 0, sizeof(ch.field[F_GROUP]));
    }

    struct output result = {tx->result + 6, 0, INLINE_CAP};
    size_t matched = 0;
    if (op == ADD) {
        for (size_t i = 0; i < tx->count; ++i)
            if (same_primary_in(&tx->items[i], &q, 1, def_grp)) return KC_DUPLICATE;
        if (tx->count == MAX_ITEMS) return KC_ALLOCATE;
        memcpy(tx->items[tx->count++].field, q.field, COLUMNS*sizeof(struct field));
        if (!write_result(&result, &q, &q, def_grp)) return KC_TOO_SMALL;
    } else {
        if (!limit) return KC_NOT_FOUND;
        uint8_t modified[MAX_ITEMS];
        memset(modified, 0, sizeof(modified));
        size_t kept = 0;
        for (size_t i = 0; i < tx->count; ++i) {
            struct item *it = &tx->items[i];
            if (matches(it, &q, def_grp)) {
                ++matched;
                if (op == COPY) {
                    if (!write_result(&result, it, &q, def_grp)) return KC_TOO_SMALL;
                    if (matched == limit) break;
                } else if (op == UPDATE) {
                    for (int f = 1; f < COLUMNS; ++f)
                        if (ch.field[f].pair.p) it->field[f] = ch.field[f];
                    modified[i] = 1;
                } else continue;
            }
            if (op == DELETE && kept != i) tx->items[kept] = *it;
            ++kept;
        }
        if (!matched) return KC_NOT_FOUND;
        if (op == DELETE) tx->count = kept;
        if (op == UPDATE) {
            if (!unique(tx)) return KC_DUPLICATE;
            for (size_t i = 0; i < tx->count; ++i) {
                if (!modified[i]) continue;
                for (size_t j = 0; j < tx->count; ++j)
                    if (i != j && same_primary_in(&tx->items[i], &tx->items[j], 1, def_grp))
                        return KC_DUPLICATE;
            }
        }
    }
    /* Build before committing. A too-large reply must not silently add an
     * item and then report failure. */
    if (xw_dict_begin(reply)) return KC_TOO_SMALL;
    if (result.len) {
        if (limit > 1) {
            uint8_t h[6];
            size_t n = header(h, SEQ, result.len);
            result.bytes -= n;
            memcpy(result.bytes, h, n);
            result.len += n;
        }
        if (result.len > INLINE_CAP || xw_dict_add_data(reply, "status", result.bytes, (uint32_t)result.len)) return KC_TOO_SMALL;
    }
    if (xw_dict_end(reply)) return KC_TOO_SMALL;
    return op == COPY ? 0 : save_items(tx, dir);
}

static int parse_blob(const xw_value *v, struct item *it) {
    if (v->type != XW_TYPE_DATA || !v->ptr || v->len > INLINE_CAP) return 0;
    struct span der = {v->ptr, v->len};
    return parse_item(&der, it) && !der.n;
}

static int dispatch(xw_reader *msg, xw_builder *reply) {
    struct item query, changes;
    memset(&query, 0, sizeof(query));
    memset(&changes, 0, sizeof(changes));
    xw_dict_iter iter;
    if (xw_dict_iter_init(msg, &iter)) return KC_PARAM;
    const char *key;
    xw_value v;
    unsigned op = 4;
    int got_query = 0, got_changes = 0, next;
    while ((next = xw_dict_next(&iter, &key, &v)) > 0) {
        if (named(key, "operation")) {
            if (op != 4 || v.type != XW_TYPE_UINT64 || v.u64 > DELETE) return KC_PARAM;
            op = (unsigned)v.u64;
        } else if (named(key, "query")) {
            if (got_query++ || !parse_blob(&v, &query)) return KC_PARAM;
        } else if (named(key, "attributesToUpdate")) {
            if (got_changes++ || !parse_blob(&v, &changes)) return KC_PARAM;
        } else return KC_PARAM;
    }
    int cls = class_of(&query);
    /* nleg selects the iOS item backend; it is not an item attribute. */
    int allowed = F_USE_DP + 1;
    if (op == COPY) allowed = FIELD_COUNT;
    if (op == ADD) allowed = F_LIMIT;
    if (next < 0 || op > DELETE || !got_query || got_changes != (op == UPDATE) ||
        !valid_fields(&query, cls, allowed, op != ADD)) return KC_PARAM;
    size_t limit;
    if (!match_limit(&query.field[F_LIMIT], &limit)) return KC_PARAM;
    if (op == UPDATE) {
        if (changes.field[F_CLASS].pair.p || !valid_fields(&changes, cls, COLUMNS, 0)) return KC_PARAM;
        int populated = 0;
        for (int f = 0; f < COLUMNS; ++f) if (changes.field[f].pair.p) populated = 1;
        if (!populated) return KC_PARAM;
    }
    struct transaction *tx = secitem_alloc(sizeof(*tx));
    if (!tx) return KC_ALLOCATE;
    resolve_default_agrp(tx);
    int dir;
    size_t len;
    int rc = secitem_store_open(&dir, &tx->input, MAX_SNAPSHOT, &len);
    if (!rc) {
        rc = read_items(tx, len);
        if (!rc) rc = perform(tx, op, &query, &changes, limit, reply, dir);
        secitem_store_close(dir);
        secitem_free(tx->input, len);
    }
    secitem_free(tx, sizeof(*tx));
    return rc;
}

static int handler(xw_reader *msg, xw_builder *reply, void *ctx) {
    (void)ctx;
    int rc = dispatch(msg, reply);
    if (!rc) return 0;
    /* Security checks for a serialized CFError, never an integer OSStatus. */
    if (xw_builder_init(reply, reply->buf, reply->cap) || xw_dict_begin(reply) ||
        xw_dict_add_dict_begin(reply, "error") || xw_dict_add_string(reply, "domain", "NSOSStatusErrorDomain") ||
        xw_dict_add_int64(reply, "code", rc) || xw_dict_end(reply) || xw_dict_end(reply)) return SVCHOST_ERR_NO_MEMORY;
    return 0;
}

int secitem_init(void) {
    return service_register(SECITEM_SERVICE_NAME, handler);
}
