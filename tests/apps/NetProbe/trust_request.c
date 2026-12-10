#include "trust_request.h"
#include "xpcwire.h"
#ifdef __APPLE__
/* Freestanding test dylib: supplied by lsk_mem.c. */
void *memcpy(void *, const void *, size_t);
void *memset(void *, int, size_t);
int memcmp(const void *, const void *, size_t);
#else
#include <string.h>
#endif

/* Known plain SSL options from the pinned client. New options do not inherit
 * the semantics of an existing option just because their wire types match. */
static const char *const option_names[TR_OPTION_COUNT] = {
    [TR_HOSTNAME]="SSLHostname", [TR_BASIC_CONSTRAINTS]="BasicConstraints", [TR_CRITICAL]="CriticalExtensions",
    [TR_TEMPORAL]="TemporalValidity", [TR_SERVER_EKU]="ServerAuthEKU", [TR_WEAK_KEY]="WeakKeySize",
    [TR_WEAK_SIG]="WeakSignature", [TR_UNPARSEABLE]="UnparseableExtension", [TR_DUP_EXTENSION]="DuplicateExtension",
    [TR_ID_LINKAGE]="IdLinkage", [TR_NONEMPTY_SUBJECT]="NonEmptySubject", [TR_BLACK_LEAF]="BlackListedLeaf",
    [TR_GRAY_LEAF]="GrayListedLeaf", [TR_SYSTEM_CT]="SystemTrustedCTRequired", [TR_NO_NETWORK]="NoNetworkAccess",
    [TR_EKU_LIST]="ExtendedKeyUsage", [TR_HASH_LIST]="SignatureHashAlgorithms", [TR_KEY_SIZE]="KeySize",
    [TR_SYSTEM_PERIOD]="SystemTrustValidityPeriod", [TR_OTHER_PERIOD]="OtherTrustValidityPeriod",
    [TR_KEY_USAGE]="KeyUsage"
};
_Static_assert(TR_OPTION_COUNT < 32, "option bitset width");

/* A field reader returns zero for success or an explicit decode error. */
static int field_index(const char *key, const char *const *names, unsigned n, uint32_t *seen) {
    for (unsigned i = 0; i < n; i++) {
        const char *a = key, *b = names[i];
        while (*a && *a == *b) { a++; b++; }
        if (*a != *b) continue;
        if (*seen & TRUST_OPTION(i)) return -TRUST_BAD_FIELD;
        *seen |= TRUST_OPTION(i);
        return (int)i;
    }
    return -TRUST_UNKNOWN_FIELD;
}

static int text_value(const xw_value *v, char *dest, size_t cap) {
    if (v->type != XW_TYPE_STRING || v->len <= 1) return TRUST_BAD_FIELD;
    if (v->len > cap) return TRUST_LIMIT;
    memcpy(dest, v->ptr, v->len); /* xw rejects embedded and missing NULs. */
    return 0;
}

static int certificates(const xw_value *v, struct trust_chain *list, struct trust_request *out) {
    uint32_t count;
    if (xw_array_len_v(v, &count) != XW_OK) return TRUST_BAD_FIELD;
    if (count > TRUST_MAX_CERTS) return TRUST_LIMIT;
    for (uint32_t i = 0; i < count; i++) {
        xw_value item;
        if (xw_array_at_v(v, i, &item) != XW_OK || item.type != XW_TYPE_DATA || !item.ptr || !item.len)
            return TRUST_BAD_FIELD;
        if (item.len > TRUST_MAX_DER || item.len > sizeof(out->der) - out->der_bytes) return TRUST_LIMIT;
        list->cert[i] = (struct trust_der){out->der_bytes, item.len};
        memcpy(out->der + out->der_bytes, item.ptr, item.len);
        out->der_bytes += item.len;
    }
    list->count = count;
    return 0;
}

static int periods(const xw_value *v, struct trust_periods *out) {
    uint32_t count;
    if (xw_array_len_v(v, &count) != XW_OK || !count) return TRUST_BAD_FIELD;
    if (count > TRUST_MAX_LIST) return TRUST_LIMIT;
    for (unsigned i = 0; i < count; i++) {
        xw_value pair, date, duration;
        uint32_t fields;
        if (xw_array_at_v(v, i, &pair) || xw_array_len_v(&pair, &fields) || fields != 2 ||
            xw_array_at_v(&pair, 0, &date) || date.type != XW_TYPE_DATE ||
            xw_array_at_v(&pair, 1, &duration) || duration.type != XW_TYPE_DOUBLE ||
            !__builtin_isfinite(duration.dbl) || duration.dbl <= 0) return TRUST_BAD_FIELD;
        out->entry[i] = (struct trust_period){date.i64, duration.dbl};
    }
    out->count = count;
    return 0;
}

static int key_sizes(const xw_value *v, struct trust_request *out) {
    const char *const names[] = {"42", "73"}; /* pinned kSecAttrKeyTypeRSA, ECSECPrimeRandom */
    xw_dict_iter it;
    if (xw_dict_iter_init_v(v, &it)) return TRUST_BAD_FIELD;
    const char *key;
    xw_value item;
    uint32_t seen = 0;
    int next;
    while ((next = xw_dict_next(&it, &key, &item)) == 1) {
        int idx = field_index(key, names, 2, &seen);
        if (idx < 0) return -idx;
        if (item.type != XW_TYPE_INT64 || item.i64 <= 0 || item.i64 > 65536) return TRUST_BAD_FIELD;
        if (idx == 0) out->rsa_min_bits = item.i64;
        else out->ec_min_bits = item.i64;
    }
    return !next && seen == 3 ? 0 : TRUST_BAD_FIELD;
}

static int algorithms(const xw_value *v, int opt, struct trust_request *out) {
    uint32_t count;
    if (xw_array_len_v(v, &count) || !count) return TRUST_BAD_FIELD;
    if (count > TRUST_MAX_LIST) return TRUST_LIMIT;
    for (unsigned i = 0; i < count; i++) {
        xw_value item;
        if (xw_array_at_v(v, i, &item)) return TRUST_BAD_FIELD;
        if (opt == TR_HASH_LIST) {
            int rc = text_value(&item, out->hash[i], sizeof(out->hash[i]));
            if (rc) return rc;
        } else {
            if (item.type != XW_TYPE_DATA || !item.ptr) return TRUST_BAD_FIELD;
            if (item.len > sizeof(out->eku[i].data)) return TRUST_LIMIT;
            out->eku[i].size = item.len;
            memcpy(out->eku[i].data, item.ptr, item.len);
        }
    }
    if (opt == TR_HASH_LIST) out->hash_count = count;
    else out->eku_count = count;
    return 0;
}

static int policy(const xw_value *v, struct trust_request *out) {
    static const char server_id[] = "1.2.840.113635.100.1.3.1++sslServer";
    xw_value pair, id, dict;
    uint32_t count;
    if (xw_array_len_v(v, &count)) return TRUST_BAD_FIELD;
    if (count != 1) return TRUST_UNSUPPORTED_POLICY;
    if (xw_array_at_v(v, 0, &pair) || xw_array_len_v(&pair, &count) || count != 2 ||
        xw_array_at_v(&pair, 0, &id) || id.type != XW_TYPE_STRING) return TRUST_BAD_FIELD;
    if (id.len != sizeof(server_id) || memcmp(id.ptr, server_id, sizeof(server_id))) return TRUST_UNSUPPORTED_POLICY;
    xw_dict_iter it;
    if (xw_array_at_v(&pair, 1, &dict) || xw_dict_iter_init_v(&dict, &it)) return TRUST_BAD_FIELD;
    xw_value val;
    const char *key;
    int next;
    while ((next = xw_dict_next(&it, &key, &val)) == 1) {
        int idx = field_index(key, option_names, TR_OPTION_COUNT, &out->options);
        if (idx < 0) return -idx;
        int rc = 0;
        switch (idx) {
        case TR_HOSTNAME: rc = text_value(&val, out->reference_name, sizeof(out->reference_name)); break;
        case TR_SYSTEM_PERIOD: rc = periods(&val, &out->system_periods); break;
        case TR_OTHER_PERIOD: rc = periods(&val, &out->other_periods); break;
        case TR_KEY_SIZE: rc = key_sizes(&val, out); break;
        case TR_KEY_USAGE: {
            /* SecPolicyCreateSSLWithKeyUsage appends [negotiated KU, 0].
             * Only the 23G90 BoringSSL generator's nonzero masks are in scope. */
            xw_value usage, no_usage;
            if (xw_array_len_v(&val, &count) || count != 2 || xw_array_at_v(&val, 0, &usage) ||
                xw_array_at_v(&val, 1, &no_usage) || usage.type != XW_TYPE_INT64 ||
                no_usage.type != XW_TYPE_INT64) return TRUST_BAD_FIELD;
            if ((usage.i64 != 1 && usage.i64 != 4) || no_usage.i64 != 0) return TRUST_UNSUPPORTED_POLICY;
            out->key_usage_count = 2;
            out->key_usage[0] = (uint32_t)usage.i64;
            out->key_usage[1] = (uint32_t)no_usage.i64;
            break;
        }
        case TR_EKU_LIST: case TR_HASH_LIST: rc = algorithms(&val, idx, out); break;
        default:
            if (val.type != XW_TYPE_BOOL) return TRUST_BAD_FIELD;
            if (val.boolean) out->true_options |= TRUST_OPTION(idx);
        }
        if (rc) return rc;
    }
    return !next && (out->options & TRUST_OPTION(TR_HOSTNAME)) ? 0 : TRUST_BAD_FIELD;
}

static int fields(xw_reader *r, struct trust_request *out) {
    enum { OP, CERTS, POLICIES, DATE, KEYCHAINS, ATTR, ANCHORS, ONLY };
    const char *const keys[] = {"operation", "certificates", "policies", "verifyDate", "keychainsAllowed",
                                "attribution", "anchors", "anchorsOnly"};
    xw_dict_iter it;
    if (xw_dict_iter_init(r, &it)) return TRUST_BAD_FIELD;
    const char *key;
    xw_value val;
    uint32_t seen = 0;
    int next;
    while ((next = xw_dict_next(&it, &key, &val)) == 1) {
        int idx = field_index(key, keys, sizeof(keys) / sizeof(*keys), &seen);
        if (idx < 0) return -idx;
        int rc = 0;
        switch (idx) {
        case OP:
            if (val.type != XW_TYPE_UINT64) return TRUST_BAD_FIELD;
            if (val.u64 != 8) return TRUST_UNSUPPORTED_POLICY;
            break;
        case CERTS: rc = certificates(&val, &out->presented, out); break;
        case POLICIES: rc = policy(&val, out); break;
        case DATE:
            /* Same 1970..2099 range as the independent serverAuth worker.
             * The ordered comparisons also reject both infinities and NaN. */
            if (val.type != XW_TYPE_DOUBLE || !(val.dbl >= -978307200.0 && val.dbl < 3124137600.0)) return TRUST_BAD_FIELD;
            out->verify_date_cf = val.dbl;
            break;
        case KEYCHAINS:
            if (val.type != XW_TYPE_BOOL) return TRUST_BAD_FIELD;
            out->keychains_allowed = val.boolean; break;
        case ATTR:
            if (val.type != XW_TYPE_UINT64) return TRUST_BAD_FIELD;
            out->attribution = val.u64; break;
        case ANCHORS: out->has_anchors = 1; rc = certificates(&val, &out->anchors, out); break;
        case ONLY:
            if (val.type != XW_TYPE_BOOL) return TRUST_BAD_FIELD;
            out->has_anchors_only = 1; out->anchors_only = val.boolean; break;
        }
        if (rc) return rc;
    }
    uint32_t required = TRUST_OPTION(ANCHORS) - 1; /* first six fields */
    if (next || (seen & required) != required || !out->presented.count ||
        (out->anchors_only && !out->has_anchors)) return TRUST_BAD_FIELD;
    return 0;
}

enum trust_decode trust_decode_request(const uint8_t *body, uint32_t size, struct trust_request *out) {
    if (!out) return TRUST_BAD_FIELD;
    memset(out, 0, sizeof(*out));
    if (size > TRUST_MAX_WIRE) return TRUST_LIMIT;
    xw_reader rd;
    if (xw_reader_init(&rd, body, size, NULL, 0)) return TRUST_BAD_WIRE;
    int rc = fields(&rd, out);
    if (!rc) return TRUST_APPLE_SSL_DECODED;
    memset(out, 0, sizeof(*out));
    return (enum trust_decode)rc;
}
