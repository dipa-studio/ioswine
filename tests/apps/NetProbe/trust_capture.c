/* Private test dylib only. Observe the pinned client's XPC types. No trust
 * decision, certificate decoding, persistent store or outgoing connection. */
#include "svchost.h"
#include <linux.h>
#ifdef NETPROBE_TYPED_CAPTURE
#include "trust_request.h"
void *memset(void *, int, size_t);
#endif

extern int g_ipc_trace;
static unsigned captures;

static int equal(const char *a, const char *b) {
    if (!a) return 0;
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

/* Never put a key received from the guest directly in a log. A dictionary
 * may use an arbitrary URL, identity or other private string as a key. */
static const char *key_label(const char *key) {
    static const char *const known[] = {
        "operation", "certificates", "anchors", "anchorsOnly", "keychainsAllowed", "policies",
        "verifyDate", "responses", "scts", "trustedLogs", "exceptions", "auditToken", "attribution",
        "SSLHostname", "ServerAuthEKU", "ExtendedKeyUsage", "TemporalValidity", "BasicConstraints",
        "CriticalExtensions", "WeakKeySize", "WeakSignature", "KeyUsage", "UnparseableExtension",
        "DuplicateExtension", "IdLinkage", "NonEmptySubject", "BlackListedLeaf", "GrayListedLeaf",
        "OtherTrustValidityPeriod", "SystemTrustValidityPeriod", "SystemTrustedCTRequired",
        "SignatureHashAlgorithms", "NoNetworkAccess", "KeySize", "42", "73",
        "eventName", "eventAttributes" /* non-evaluation analytics envelope, never log the values */
    };
    for (unsigned i = 0; i < sizeof(known) / sizeof(*known); i++)
        if (equal(key, known[i])) return known[i];
    return "other";
}

static void text(const char *s) {
    size_t len = 0;
    while (s[len]) len++;
    sys_write(2, s, len);
}

static void number(uint32_t n) {
    char digits[10];
    size_t pos = sizeof(digits);
    do { digits[--pos] = '0' + n % 10; n /= 10; } while (n);
    sys_write(2, digits + pos, sizeof(digits) - pos);
}

/* A valid xw_reader owns the bounds checks. No data/UUID/string buffer or
 * out-of-line descriptor is ever dereferenced here. Limit both work and log. */
static void shape(const xw_value *v, const char *label, unsigned depth, unsigned *budget) {
    if (!*budget) return;
    --*budget;
    text("[trust-capture] depth="); number(depth); text(" key="); text(label);
    text(" type="); number(v->type);
    if (v->type == XW_TYPE_DATA || v->type == XW_TYPE_STRING || v->type == XW_TYPE_UUID) {
        text(" bytes="); number(v->len);
        if (v->desc != XW_NO_DESC) text(" ool");
    }
    uint32_t count = 0;
    if (v->type == XW_TYPE_ARRAY && xw_array_len_v(v, &count) == XW_OK) {
        text(" items="); number(count);
    }
    text("\n");
    if (depth >= 6) return;
    xw_value child;
    if (v->type == XW_TYPE_DICTIONARY) {
        xw_dict_iter iter;
        const char *key;
        if (xw_dict_iter_init_v(v, &iter) != XW_OK) return;
        while (*budget && xw_dict_next(&iter, &key, &child) == 1)
            shape(&child, key_label(key), depth + 1, budget);
    } else if (v->type == XW_TYPE_ARRAY) {
        for (uint32_t i = 0; i < count && *budget; i++) {
            if (xw_array_at_v(v, i, &child) != XW_OK) break;
            shape(&child, "item", depth + 1, budget);
        }
    }
}

static int capture(xw_reader *request, xw_builder *reply, void *unused) {
    (void)unused;
    /* Service handlers run under ipc_lock. Log at most eight requests per
     * private guest process; all requests, even after this limit, fail. */
    if (captures < 8) {
        captures++;
        xw_value root, op;
        int eval = xw_dict_find(request, "operation", &op) == XW_OK &&
                   op.type == XW_TYPE_UINT64 && op.u64 == 8;
        text(eval ? "[trust-capture] begin evaluate\n" : "[trust-capture] begin other\n");
        unsigned budget = 64;
        if (xw_reader_root(request, &root) == XW_OK) shape(&root, "root", 0, &budget);
        text(budget ? "[trust-capture] end\n" : "[trust-capture] end node-limit\n");
#ifdef NETPROBE_TYPED_CAPTURE
        if (eval) {
            /* Private observer only, serialized by svchost. Never call a
             * verifier here. Do not retain owned inputs after this receipt. */
            static struct trust_request parsed;
            enum trust_decode rc = trust_decode_request(request->buf, request->len, &parsed);
            text("[trust-capture] decoder="); number(rc); text("\n");
            if (rc == TRUST_APPLE_SSL_DECODED) {
                text("[trust-capture] policy-shape KeyUsage=");
                text((parsed.options & TRUST_OPTION(TR_KEY_USAGE)) ? "int64-array" : "absent");
                text(" NoNetworkAccess=");
                text((parsed.options & TRUST_OPTION(TR_NO_NETWORK)) ? "bool\n" : "absent\n");
            }
            memset(&parsed, 0, sizeof(parsed));
        }
#endif
    }
    /* The client decodes error as a CFError dictionary. Do not send a
     * SecTrustResultType, a fabricated path, or a policy rejection. */
    if (xw_dict_begin(reply) != XW_OK || xw_dict_add_dict_begin(reply, "error") != XW_OK ||
        xw_dict_add_string(reply, "domain", "NSOSStatusErrorDomain") != XW_OK ||
        xw_dict_add_int64(reply, "code", -4 /* errSecUnimplemented */) != XW_OK ||
        xw_dict_end(reply) != XW_OK || xw_dict_end(reply) != XW_OK) return SVCHOST_ERR_NO_MEMORY;
    return 0;
}

/* Only the private build redirects daemons.c's single svchost_init call. */
int netprobe_trust_capture_init(void) {
    int rc = svchost_init();
    if (rc || !equal(lsk_getenv("IOSWINE_TRUST_CAPTURE"), "1")) return rc;
    const char *arm = lsk_getenv("IOSWINE_NET_FIXTURE_PROBE");
    if (!equal(arm, "trust-ca") && !equal(arm, "trust-default") && !equal(arm, "trust-wrong-name") &&
        !equal(arm, "urlsession") && !equal(arm, "urlsession-trusted")) return rc;
    /* Generic svchost IPC tracing can print bytes for an unparseable payload.
     * Refuse to register in that mode, or to overwrite another evaluator. */
    if (g_ipc_trace || svchost_lookup_port("com.apple.trustd") != MACH_PORT_NULL) {
        text("[trust-capture] refused: IPC tracing or service already active\n");
        return KERN_FAILURE;
    }
    rc = service_register("com.apple.trustd", capture);
    text(rc ? "[trust-capture] registration failed\n" : "[trust-capture] capture-only service registered\n");
    return rc;
}
