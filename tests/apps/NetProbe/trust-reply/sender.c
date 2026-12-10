/* Private NetProbe reply-reader experiment. The selected case supplies the
 * outcome; nothing here verifies a certificate or can emit an acceptance. */
#include "svchost.h"
#include "trust_request.h"
#include <linux.h>

extern int g_ipc_trace;
void *memset(void *, int, size_t);

struct reply_case {
    const char *name, *probe;
    const char *details;
    size_t details_len;
};

/* Complete, fixed DER plists. Each array has one dictionary per chain
 * element. A check is a UTF8String/BOOLEAN FALSE pair; 31 00 is an empty
 * dictionary. Exclude the C string terminator but retain all embedded NULs. */
#define BLOB(s) (s), sizeof(s) - 1
static const struct reply_case cases[] = {
    {"wrong-host", "trust-wrong-name",
     BLOB("\x30\x16\x31\x12\x30\x10\x0c\x0b" "SSLHostname" "\x01\x01\x00\x31\x00")},
    {"missing-issuer", "trust-default",
     BLOB("\x30\x1c\x31\x1a\x30\x18\x0c\x13" "MissingIntermediate" "\x01\x01\x00")},
    {"untrusted-root", "trust-ca",
     BLOB("\x30\x18\x31\x00\x31\x14\x30\x12\x0c\x0d" "AnchorTrusted" "\x01\x01\x00")},
    {"expired", "trust-ca",
     BLOB("\x30\x1b\x31\x17\x30\x15\x0c\x10" "TemporalValidity" "\x01\x01\x00\x31\x00")},
    {"no-details", "trust-ca", NULL, 0},
    {"malformed-details", "trust-ca", BLOB("\x31\x00")}, /* dictionary instead of array */
    {"service-error", "trust-ca", NULL, 0},
};

static int equal(const char *a, const char *b) {
    if (!a || !b) return 0;
    while (*a && *a == *b) { ++a; ++b; }
    return *a == *b;
}

static void log_text(const char *s) {
    size_t len = 0;
    while (s[len]) ++len;
    sys_write(2, s, len);
}

/* Reset even a partially built policy reply before returning an error. */
static int service_error(xw_builder *reply) {
    if (xw_builder_init(reply, reply->buf, reply->cap) || xw_dict_begin(reply) ||
        xw_dict_add_dict_begin(reply, "error") ||
        xw_dict_add_string(reply, "domain", "NSOSStatusErrorDomain") ||
        xw_dict_add_int64(reply, "code", -4) || xw_dict_end(reply) || xw_dict_end(reply))
        return SVCHOST_ERR_NO_MEMORY;
    return 0;
}

static int write_rejection(xw_builder *reply, const struct reply_case *test,
                           const struct trust_request *request) {
    struct trust_der leaf = request->presented.cert[0];
    if (xw_dict_begin(reply) ||
        xw_dict_add_int64(reply, "result", 5 /* kSecTrustResultRecoverableTrustFailure */) ||
        (test->details && xw_dict_add_data(reply, "details", test->details, test->details_len)) ||
        xw_dict_add_array_begin(reply, "chain") ||
        xw_add_data(reply, request->der + leaf.offset, leaf.size)) return -1;
    if (request->anchors.count) {
        /* The dedicated trust-ca and wrong-name probes each have one public
         * CA. Use it only as the second returned chain element in the fixture. */
        struct trust_der ca = request->anchors.cert[0];
        if (xw_add_data(reply, request->der + ca.offset, ca.size)) return -1;
    }
    return xw_array_end(reply) || xw_dict_end(reply);
}

static int send_case(xw_reader *message, xw_builder *reply, void *ctx) {
    const struct reply_case *test = ctx;
    /* svchost serializes these small inline replies under ipc_lock. Use the
     * existing decoder without a large stack allocation or OOL data access. */
    static struct trust_request request;
    int with_ca = !equal(test->probe, "trust-default");
    const char *host = equal(test->probe, "trust-wrong-name") ? "wrong.invalid" : "localhost";
    int sent = 0;
    if (!message->ndescs &&
        trust_decode_request(message->buf, message->len, &request) == TRUST_APPLE_SSL_DECODED &&
        request.presented.count == 1 && request.anchors.count == (unsigned)with_ca &&
        request.anchors_only == with_ca && equal(request.reference_name, host)) {
        sent = equal(test->name, "service-error") ? service_error(reply) == 0
                                                  : write_rejection(reply, test, &request) == 0;
    }
    memset(&request, 0, sizeof(request));
    if (!sent) {
        log_text("[trust-reply] fallback: request shape or reply capacity\n");
        return service_error(reply);
    }
    log_text("[trust-reply] sent "); log_text(test->name); log_text("\n");
    return 0;
}

int netprobe_trust_reply_init(void) {
    int rc = svchost_init();
    if (rc) return rc;
    const char *name = lsk_getenv("IOSWINE_TRUST_REPLY_CASE");
    const char *probe = lsk_getenv("IOSWINE_NET_FIXTURE_PROBE");
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        if (!equal(name, cases[i].name) || !equal(probe, cases[i].probe)) continue;
        if (g_ipc_trace || svchost_lookup_port("com.apple.trustd") != MACH_PORT_NULL)
            return KERN_FAILURE;
        return svchost_register("com.apple.trustd", send_case, (void *)&cases[i], NULL);
    }
    return rc;
}
