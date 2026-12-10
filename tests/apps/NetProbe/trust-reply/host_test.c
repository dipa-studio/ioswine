/* Exercise the actual private registration, request handler and CPX reader.
 * The synthetic cert bytes have the captured lengths; no crypto is involved. */
#include "svchost.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

int netprobe_trust_reply_init(void);
int g_ipc_trace;
static const char *selected, *arm;
static mach_port_name_t existing;
static svchost_handler_t handler;
static void *context;

const char *lsk_getenv(const char *name) {
    if (!strcmp(name, "IOSWINE_TRUST_REPLY_CASE")) return selected;
    if (!strcmp(name, "IOSWINE_NET_FIXTURE_PROBE")) return arm;
    return NULL;
}
int svchost_init(void) { return 0; }
mach_port_name_t svchost_lookup_port(const char *name) {
    assert(!strcmp(name, "com.apple.trustd"));
    return existing;
}
int svchost_register(const char *name, svchost_handler_t fn, void *ctx, mach_port_name_t *port) {
    assert(!strcmp(name, "com.apple.trustd") && ctx && !port);
    handler = fn; context = ctx;
    return 0;
}

static const uint8_t leaf[466] = {0x30, 0x82, 0x01, 0xce};
static const uint8_t ca[390] = {0x30, 0x82, 0x01, 0x82};

static void send_request(uint64_t operation, const char *hostname, int with_ca,
                         uint32_t capacity, xw_reader *received) {
    uint8_t request_bytes[2048];
    static uint8_t response[SVCHOST_MAX_REPLY_BODY];
    xw_reader request;
    xw_builder b, reply;
    assert(!xw_builder_init(&b, request_bytes, sizeof(request_bytes)) && !xw_dict_begin(&b));
    assert(!xw_dict_add_uint64(&b, "operation", operation));
    assert(!xw_dict_add_array_begin(&b, "certificates") && !xw_add_data(&b, leaf, sizeof(leaf)) && !xw_array_end(&b));
    if (with_ca) {
        assert(!xw_dict_add_array_begin(&b, "anchors") && !xw_add_data(&b, ca, sizeof(ca)) && !xw_array_end(&b));
        assert(!xw_dict_add_bool(&b, "anchorsOnly", 1));
    }
    assert(!xw_dict_add_double(&b, "verifyDate", 800000000.0));
    assert(!xw_dict_add_uint64(&b, "attribution", 0) && !xw_dict_add_bool(&b, "keychainsAllowed", 1));
    assert(!xw_dict_add_array_begin(&b, "policies") && !xw_array_begin(&b));
    assert(!xw_add_string(&b, "1.2.840.113635.100.1.3.1++sslServer") && !xw_dict_begin(&b));
    assert(!xw_dict_add_string(&b, "SSLHostname", hostname) && !xw_dict_add_bool(&b, "NoNetworkAccess", 1));
    assert(!xw_dict_end(&b) && !xw_array_end(&b) && !xw_array_end(&b) && !xw_dict_end(&b));
    assert(!xw_reader_init(&request, request_bytes, b.len, NULL, 0));
    assert(capacity <= sizeof(response));
    assert(!xw_builder_init(&reply, response, capacity) && !handler(&request, &reply, context));
    assert(reply.depth == 0 && !reply.ndescs && !reply.err);
    assert(!xw_reader_init(received, response, reply.len, NULL, 0));
}

static void check_service_error(xw_reader *r) {
    xw_value error, val;
    assert(xw_dict_find(r, "result", &val) == XW_ERR_NOT_FOUND);
    assert(xw_dict_find(r, "details", &val) == XW_ERR_NOT_FOUND);
    assert(xw_dict_find(r, "chain", &val) == XW_ERR_NOT_FOUND);
    assert(!xw_dict_find(r, "error", &error) && error.type == XW_TYPE_DICTIONARY);
    assert(!xw_dict_find_v(&error, "domain", &val) && val.type == XW_TYPE_STRING);
    assert(!strcmp((const char *)val.ptr, "NSOSStatusErrorDomain"));
    assert(!xw_dict_find_v(&error, "code", &val) && val.type == XW_TYPE_INT64 && val.i64 == -4);
}

/* Independent structural read of the fixture's short, definite-length DER
 * values. Check contents and exact exhaustion of every nested value. */
struct bytes { const uint8_t *p; size_t len; };
static struct bytes take(struct bytes *in, uint8_t tag) {
    assert(in->len >= 2 && in->p[0] == tag);
    size_t n = in->p[1];
    assert(n < 128 && n <= in->len - 2);
    struct bytes value = {in->p + 2, n};
    in->p += 2 + n; in->len -= 2 + n;
    return value;
}

struct expectation { const char *name, *probe, *key; unsigned failure_index; };
static void check_rejection(xw_reader *r, const struct expectation *test, unsigned count) {
    xw_value v, chain, cert;
    uint32_t items;
    assert(xw_dict_find(r, "error", &v) == XW_ERR_NOT_FOUND);
    assert(!xw_dict_find(r, "result", &v) && v.type == XW_TYPE_INT64 && v.i64 == 5);
    assert(!xw_dict_find(r, "chain", &chain) && !xw_array_len_v(&chain, &items) && items == count);
    for (unsigned i = 0; i < count; ++i) {
        assert(!xw_array_at_v(&chain, i, &cert) && cert.type == XW_TYPE_DATA && cert.desc == XW_NO_DESC);
        assert(cert.len == (i ? sizeof(ca) : sizeof(leaf)) && !memcmp(cert.ptr, i ? ca : leaf, cert.len));
    }
    if (!strcmp(test->name, "no-details")) {
        assert(xw_dict_find(r, "details", &v) == XW_ERR_NOT_FOUND);
        return;
    }
    assert(!xw_dict_find(r, "details", &v) && v.type == XW_TYPE_DATA && v.desc == XW_NO_DESC);
    struct bytes der = {v.ptr, v.len};
    if (!strcmp(test->name, "malformed-details")) {
        assert(!take(&der, 0x31).len && !der.len); /* valid dictionary; not an array */
        return;
    }
    struct bytes array = take(&der, 0x30);
    assert(!der.len && test->failure_index < count);
    for (unsigned i = 0; i < count; ++i) {
        struct bytes dict = take(&array, 0x31);
        if (i == test->failure_index) {
            struct bytes pair = take(&dict, 0x30);
            struct bytes key = take(&pair, 0x0c);
            struct bytes value = take(&pair, 0x01);
            assert(key.len == strlen(test->key) && !memcmp(key.p, test->key, key.len));
            assert(value.len == 1 && value.p[0] == 0 && !pair.len);
        }
        assert(!dict.len);
    }
    assert(!array.len);
}

int main(void) {
    arm = "trust-ca";
    assert(!netprobe_trust_reply_init() && !handler);
    selected = "wrong-host";
    assert(!netprobe_trust_reply_init() && !handler); /* mismatched opt-ins */
    selected = "expired"; g_ipc_trace = 1;
    assert(netprobe_trust_reply_init() != 0 && !handler);
    g_ipc_trace = 0; existing = 7;
    assert(netprobe_trust_reply_init() != 0 && !handler);
    existing = 0;
    const struct expectation tests[] = {
        {"wrong-host", "trust-wrong-name", "SSLHostname", 0},
        {"missing-issuer", "trust-default", "MissingIntermediate", 0},
        {"untrusted-root", "trust-ca", "AnchorTrusted", 1},
        {"expired", "trust-ca", "TemporalValidity", 0},
        {"no-details", "trust-ca", NULL, 0}, {"malformed-details", "trust-ca", NULL, 0},
        {"service-error", "trust-ca", NULL, 0},
    };
    xw_reader r;
    for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); ++i) {
        selected = tests[i].name; arm = tests[i].probe; handler = NULL;
        assert(!netprobe_trust_reply_init() && handler);
        const char *host = !strcmp(arm, "trust-wrong-name") ? "wrong.invalid" : "localhost";
        int with_ca = strcmp(arm, "trust-default") != 0;
        send_request(8, host, with_ca, SVCHOST_MAX_REPLY_BODY, &r);
        if (!strcmp(selected, "service-error")) check_service_error(&r);
        else check_rejection(&r, &tests[i], 1 + with_ca);
        printf("%s: %u inline reply bytes\n", selected, r.len);
    }
    selected = "expired"; arm = "trust-ca";
    assert(!netprobe_trust_reply_init());
    send_request(8, "localhost", 1, 700, &r); /* room for leaf but not CA */
    check_service_error(&r);
    send_request(9, "localhost", 1, SVCHOST_MAX_REPLY_BODY, &r);
    check_service_error(&r);
    send_request(8, "other.invalid", 1, SVCHOST_MAX_REPLY_BODY, &r);
    check_service_error(&r);
    puts("trust-reply: four synthetic rejections, three controls, gates and fallbacks OK");
}
