/* Synthetic structural replay, no service, private data or crypto involved. */
#include "trust_request.h"
#include "xpcwire.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#define ADD(x) assert((x) == XW_OK)
enum variant { NORMAL, DEFAULT_STORE, EMPTY_ANCHORS, ADDITIVE, ANCHOR_WITHOUT_ARRAY, OOL, BAD_CHAIN,
    HUGE_CERT, MANY_CERTS, LONG_NAME, NO_HOST, CLIENT_POLICY, EXTRA_POLICY, EXTRA_TOP, EXTRA_OPTION,
    DUP_FIELD, DUP_OPTION, DUP_KEYSIZE, UNKNOWN_KEYTYPE, BAD_KEYSIZE, BAD_EKU, HUGE_HASH_LIST,
    BAD_DURATION, BAD_EPOCH_TYPE, NAN_TIME, FAR_TIME, WRONG_OP, NO_ATTR, BAD_BOOL, WRONG_TOP,
    ONLINE_SIGN, ONLINE_ENC, KU_FALSE, KU_EMPTY, KU_SCALAR, KU_WRONG_TYPE, KU_EXTRA, KU_NEGATIVE,
    KU_OVERFLOW, KU_UNKNOWN, KU_REVERSED, KU_UNKNOWN_SECOND, KU_DUP };
static const char id[] = "1.2.840.113635.100.1.3.1++sslServer";
static uint8_t body[TRUST_MAX_WIRE], der[TRUST_MAX_DER+1];
static struct trust_request result;

static void key_usage_fixture(xw_builder *b, enum variant v) {
    if (v == KU_FALSE) { ADD(xw_dict_add_bool(b, "KeyUsage", 0)); return; }
    if (v == KU_SCALAR) { ADD(xw_dict_add_int64(b, "KeyUsage", 1)); return; }
    int64_t first = 1, second = 0;
    switch (v) {
    case ONLINE_ENC: first = 4; break;
    case KU_NEGATIVE: first = -1; break;
    case KU_OVERFLOW: first = INT64_C(0x100000001); break;
    case KU_UNKNOWN: first = 2; break;
    case KU_REVERSED: first = 0; second = 1; break;
    case KU_UNKNOWN_SECOND: second = 4; break;
    default: break;
    }
    ADD(xw_dict_add_array_begin(b, "KeyUsage"));
    if (v != KU_EMPTY) {
        if (v == KU_WRONG_TYPE) ADD(xw_add_uint64(b, 1)); else ADD(xw_add_int64(b, first));
        ADD(xw_add_int64(b, second));
        if (v == KU_EXTRA) ADD(xw_add_int64(b, 0));
    }
    ADD(xw_array_end(b));
    if (v == KU_DUP) ADD(xw_dict_add_bool(b, "KeyUsage", 0));
}

static void make_policy(xw_builder *b, enum variant v) {
    ADD(xw_dict_add_array_begin(b, "policies"));
    ADD(xw_array_begin(b)); ADD(xw_add_string(b, v == CLIENT_POLICY ? "sslClient" : id)); ADD(xw_dict_begin(b));
    char long_name[255]; memset(long_name, 'x', sizeof(long_name)-1); long_name[sizeof(long_name)-1] = 0;
    if (v != NO_HOST) ADD(xw_dict_add_string(b, "SSLHostname", v == LONG_NAME ? long_name : "localhost"));
    if (v == DUP_OPTION) ADD(xw_dict_add_string(b, "SSLHostname", "other"));
    if (v == EXTRA_OPTION) ADD(xw_dict_add_bool(b, "UnknownPin", 0));
    if (v >= ONLINE_SIGN) key_usage_fixture(b, v);
    else ADD(xw_dict_add_bool(b, "NoNetworkAccess", 1));
    const char *bools[] = {"BasicConstraints", "CriticalExtensions", "TemporalValidity", "ServerAuthEKU",
        "WeakKeySize", "WeakSignature", "UnparseableExtension", "DuplicateExtension",
        "IdLinkage", "NonEmptySubject", "BlackListedLeaf", "GrayListedLeaf", "SystemTrustedCTRequired"};
    for (unsigned i = 0; i < sizeof(bools)/sizeof(*bools); i++) {
        if (v == BAD_BOOL && i == 0) ADD(xw_dict_add_int64(b, bools[i], 1));
        else ADD(xw_dict_add_bool(b, bools[i], i != 0)); /* false vs absent */
    }
    ADD(xw_dict_add_array_begin(b, "ExtendedKeyUsage"));
    ADD(xw_add_data(b, "", 0));
    ADD(xw_add_data(b, der, v == BAD_EKU ? 33 : 8)); ADD(xw_array_end(b));
    ADD(xw_dict_add_array_begin(b, "SignatureHashAlgorithms"));
    for (unsigned i = 0; i < (v == HUGE_HASH_LIST ? 9u : 1u); i++) ADD(xw_add_string(b, "SignatureDigestMD5"));
    ADD(xw_array_end(b));
    ADD(xw_dict_add_dict_begin(b, "KeySize")); ADD(xw_dict_add_int64(b, "42", 2048));
    ADD(xw_dict_add_int64(b, v == DUP_KEYSIZE ? "42" : v == UNKNOWN_KEYTYPE ? "unrecognized" : "73", v == BAD_KEYSIZE ? -1 : 256));
    ADD(xw_dict_end(b));
    const char *schedules[] = {"SystemTrustValidityPeriod", "OtherTrustValidityPeriod"};
    for (unsigned i = 0; i < 2; i++) {
        ADD(xw_dict_add_array_begin(b, schedules[i])); ADD(xw_array_begin(b));
        if (v == BAD_EPOCH_TYPE) ADD(xw_add_int64(b, 7)); else ADD(xw_add_date(b, 7));
        ADD(xw_add_double(b, v == BAD_DURATION ? INFINITY : 12.5)); ADD(xw_array_end(b)); ADD(xw_array_end(b));
    }
    ADD(xw_dict_end(b)); ADD(xw_array_end(b));
    if (v == EXTRA_POLICY) ADD(xw_add_null(b));
    ADD(xw_array_end(b));
}

static uint32_t fixture(enum variant v) {
    xw_builder b;
    ADD(xw_builder_init(&b, body, sizeof(body)));
    if (v == WRONG_TOP) { ADD(xw_array_begin(&b)); ADD(xw_array_end(&b)); return b.len; }
    ADD(xw_dict_begin(&b)); ADD(xw_dict_add_uint64(&b, "operation", v == WRONG_OP ? 9 : 8));
    ADD(xw_dict_add_array_begin(&b, "certificates"));
    unsigned count = v == BAD_CHAIN ? 0 : v == MANY_CERTS ? 17 : 2;
    for (unsigned i = 0; i < count; i++) {
        if (v == OOL) ADD(xw_add_data_ool(&b, 123456, 0xdead, XW_MSG_TYPE_COPY_SEND));
        else ADD(xw_add_data(&b, der, v == HUGE_CERT ? sizeof(der) : 11+i));
    }
    ADD(xw_array_end(&b));
    if (v != DEFAULT_STORE && v != ANCHOR_WITHOUT_ARRAY && v < ONLINE_SIGN) {
        ADD(xw_dict_add_array_begin(&b, "anchors"));
        if (v != EMPTY_ANCHORS) ADD(xw_add_data(&b, der, 4));
        ADD(xw_array_end(&b));
    }
    if (v != DEFAULT_STORE && v < ONLINE_SIGN) ADD(xw_dict_add_bool(&b, "anchorsOnly", v != ADDITIVE));
    ADD(xw_dict_add_bool(&b, "keychainsAllowed", 1));
    if (v == DUP_FIELD) ADD(xw_dict_add_bool(&b, "keychainsAllowed", 0));
    if (v != NO_ATTR) ADD(xw_dict_add_uint64(&b, "attribution", 3));
    ADD(xw_dict_add_double(&b, "verifyDate", v == NAN_TIME ? NAN : v == FAR_TIME ? 3124137600.0 : 800000000.25));
    if (v == EXTRA_TOP) {
        ADD(xw_dict_add_array_begin(&b, "exceptions"));
        ADD(xw_array_end(&b));
    }
    make_policy(&b, v);
    ADD(xw_dict_end(&b)); return b.len;
}

int main(void) {
    memset(der, 0x53, sizeof(der));
    for (int v = NORMAL; v <= ADDITIVE; v++) {
        uint32_t n = fixture((enum variant)v);
        assert(trust_decode_request(body, n, &result) == TRUST_APPLE_SSL_DECODED);
        memset(body, 0x71, n); /* Input may expire before a worker reads output. */
        assert(!strcmp(result.reference_name, "localhost") && result.verify_date_cf == 800000000.25);
        assert(result.presented.count == 2 && result.presented.cert[1].offset == 11);
        assert(result.der[11] == 0x53 && result.presented.cert[1].size == 12);
        assert(result.has_anchors == (v != DEFAULT_STORE) && result.has_anchors_only == (v != DEFAULT_STORE));
        assert(result.anchors.count == (unsigned)(v == NORMAL || v == ADDITIVE));
        assert(result.anchors_only == (v == NORMAL || v == EMPTY_ANCHORS));
        assert(result.attribution == 3 && result.keychains_allowed);
        assert(result.options == ((TRUST_OPTION(TR_OPTION_COUNT)-1) & ~TRUST_OPTION(TR_KEY_USAGE)));
        assert(!result.key_usage_count);
        assert(!(result.true_options & TRUST_OPTION(TR_BASIC_CONSTRAINTS)));
        assert(result.true_options & TRUST_OPTION(TR_NO_NETWORK));
        assert(result.eku_count == 2 && result.eku[0].size == 0 && result.eku[1].size == 8 && result.eku[1].data[3] == 0x53);
        assert(result.hash_count == 1 && !strcmp(result.hash[0], "SignatureDigestMD5"));
        assert(result.rsa_min_bits == 2048 && result.ec_min_bits == 256);
        assert(result.system_periods.entry[0].start_unix_ns == 7 && result.other_periods.entry[0].max_seconds == 12.5);
    }
    for (enum variant v = ONLINE_SIGN; v <= ONLINE_ENC; v++) {
        uint32_t n = fixture(v);
        assert(trust_decode_request(body, n, &result) == TRUST_APPLE_SSL_DECODED);
        assert(!result.has_anchors && !result.has_anchors_only && !result.anchors_only);
        assert(!(result.options & TRUST_OPTION(TR_NO_NETWORK)) && (result.options & TRUST_OPTION(TR_KEY_USAGE)));
        assert(result.key_usage_count == 2 && result.key_usage[0] == (v == ONLINE_SIGN ? 1u : 4u));
        assert(result.key_usage[1] == 0);
    }
    const struct { enum variant variant; enum trust_decode error; } cases[] = {
        {ANCHOR_WITHOUT_ARRAY, TRUST_BAD_FIELD}, {OOL, TRUST_BAD_WIRE}, {BAD_CHAIN, TRUST_BAD_FIELD},
        {HUGE_CERT, TRUST_LIMIT}, {MANY_CERTS, TRUST_LIMIT}, {LONG_NAME, TRUST_LIMIT}, {NO_HOST, TRUST_BAD_FIELD},
        {CLIENT_POLICY, TRUST_UNSUPPORTED_POLICY}, {EXTRA_POLICY, TRUST_UNSUPPORTED_POLICY},
        {EXTRA_TOP, TRUST_UNKNOWN_FIELD}, {EXTRA_OPTION, TRUST_UNKNOWN_FIELD}, {DUP_FIELD, TRUST_BAD_FIELD},
        {DUP_OPTION, TRUST_BAD_FIELD}, {DUP_KEYSIZE, TRUST_BAD_FIELD}, {UNKNOWN_KEYTYPE, TRUST_UNKNOWN_FIELD},
        {BAD_KEYSIZE, TRUST_BAD_FIELD}, {BAD_EKU, TRUST_LIMIT}, {HUGE_HASH_LIST, TRUST_LIMIT},
        {BAD_DURATION, TRUST_BAD_FIELD}, {BAD_EPOCH_TYPE, TRUST_BAD_FIELD}, {NAN_TIME, TRUST_BAD_FIELD},
        {FAR_TIME, TRUST_BAD_FIELD}, {WRONG_OP, TRUST_UNSUPPORTED_POLICY}, {NO_ATTR, TRUST_BAD_FIELD},
        {BAD_BOOL, TRUST_BAD_FIELD}, {WRONG_TOP, TRUST_BAD_FIELD}, {KU_FALSE, TRUST_BAD_FIELD},
        {KU_EMPTY, TRUST_BAD_FIELD}, {KU_SCALAR, TRUST_BAD_FIELD}, {KU_WRONG_TYPE, TRUST_BAD_FIELD},
        {KU_EXTRA, TRUST_BAD_FIELD}, {KU_NEGATIVE, TRUST_UNSUPPORTED_POLICY}, {KU_OVERFLOW, TRUST_UNSUPPORTED_POLICY},
        {KU_UNKNOWN, TRUST_UNSUPPORTED_POLICY}, {KU_REVERSED, TRUST_UNSUPPORTED_POLICY},
        {KU_UNKNOWN_SECOND, TRUST_UNSUPPORTED_POLICY}, {KU_DUP, TRUST_BAD_FIELD}
    };
    for (unsigned i = 0; i < sizeof(cases)/sizeof(*cases); i++) {
        uint32_t n = fixture(cases[i].variant);
        assert(trust_decode_request(body, n, &result) == cases[i].error);
        assert(!result.der_bytes && !result.options && !result.reference_name[0] && !result.key_usage_count);
    }
    uint32_t n = fixture(NORMAL);
    uint32_t offsets[4], found = 0;
    for (uint32_t i = 0; i + 17 < n; i++) {
        if (!memcmp(body+i, "operation\0", 10) || !memcmp(body+i, "SSLHostname\0", 12) ||
            !memcmp(body+i, "verifyDate\0", 11) || !memcmp(body+i, "ExtendedKeyUsage\0", 17)) {
            assert(found < 4); offsets[found++] = i;
        }
    }
    assert(found == 4);
    for (unsigned j = 0; j < found; j++) {
        uint32_t prefix = offsets[j];
        assert(trust_decode_request(body, prefix, &result) == TRUST_BAD_WIRE);
        assert(!result.der_bytes);
    }
    assert(trust_decode_request(body, n - 1, &result) == TRUST_BAD_WIRE);
    assert(trust_decode_request(body, UINT32_MAX, &result) == TRUST_LIMIT);
    assert(trust_decode_request(body, n, NULL) == TRUST_BAD_FIELD);
    puts("trust request: 4 anchor shapes, 2 TLS policy alternatives, 44 malformed/unknown/limit cases OK");
}
