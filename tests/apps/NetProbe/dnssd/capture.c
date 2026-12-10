/* Private NetProbe service: inspect the DNS-SD command, then refuse it.
 * No ACK, result event, records, retained connection, or host resolver. */
#include "svchost.h"
#ifdef __linux__
#include <unistd.h>
#define sys_write write
#else
#include "linux.h"
#endif

#define DNS_SERVICE "com.apple.dnssd.service"
enum { BAD_PARAM = -65540, UNSUPPORTED = -65544, MAX_RECEIPTS = 12, MAX_FIELDS = 32 };
extern int g_ipc_trace;
static unsigned receipts; /* svchost dispatch holds ipc_lock. */

static int equal(const char *s, const char *label) {
    if (!s) return 0;
    while (*s && *s == *label) { ++s; ++label; }
    return *s == *label;
}

/* Every string passed to append() is a static label. Emit a whole line at
 * once so it can be correlated across worker threads. No guest strings,
 * addresses, UUIDs, account/delegate identities or opaque bytes are logged. */
struct line { char bytes[160]; unsigned size; };
static void append(struct line *l, const char *s) {
    while (*s && l->size < sizeof(l->bytes) - 1) l->bytes[l->size++] = *s++;
}
static void number(struct line *l, uint64_t value) {
    char digits[21]; unsigned n = 0;
    do { digits[n++] = (char)('0' + value % 10); value /= 10; } while (value);
    while (n && l->size < sizeof(l->bytes) - 1) l->bytes[l->size++] = digits[--n];
}
static void emit(struct line *l) {
    l->bytes[l->size++] = '\n';
    sys_write(2, l->bytes, l->size);
}

static int string_is(const xw_value *v, const char *label) {
    return v->type == XW_TYPE_STRING && equal((const char *)v->ptr, label);
}

/* From the setters in the pinned libdns_services.dylib. Only the three
 * routing selectors, policy booleans, and exact fixture labels have values
 * in the receipt. Other options are recorded by type/length only. */
enum field { HOST, FLAGS, IFINDEX, PROTOCOLS, SCHEME, ENCRYPTED, CACHE_ONLY, FAILOVER,
             NO_ENCRYPTED, VALIDATION, PRIVACY, ACCOUNT, DELEGATE, FALLBACK, RESOLVERS, OTHER };
static const char *const param_names[] = {
    "hostname", "flags", "interface_index", "protocols", "service_scheme", "need_encryption",
    "use_cache_only", "use_failover", "prohibit_encrypted_dns", "validation_data", "log_privacy_level",
    "account_id", "delegate_id", "fallback_config", "resolver_uuids", "other"
};

static void field_line(unsigned seq, const char *key, const xw_value *v, enum field field) {
    struct line l = {0};
    append(&l, "[dnssd-capture] seq="); number(&l, seq);
    append(&l, " key="); append(&l, key); append(&l, " type="); number(&l, v->type);
    if (field == HOST || field == SCHEME) {
        const char *match = field == HOST ? "localhost" : "https";
        append(&l, " match="); append(&l, string_is(v, match) ? match : "other");
    } else if (field >= FLAGS && field <= PROTOCOLS && v->type == XW_TYPE_UINT64) {
        append(&l, " value="); number(&l, v->u64);
    } else if (field >= ENCRYPTED && field <= NO_ENCRYPTED && v->type == XW_TYPE_BOOL) {
        append(&l, " value="); number(&l, v->boolean);
    }
    if (v->type == XW_TYPE_ARRAY) {
        uint32_t n;
        if (!xw_array_len_v(v, &n)) { append(&l, " items="); number(&l, n); }
    } else if (v->type == XW_TYPE_STRING || v->type == XW_TYPE_DATA || v->type == XW_TYPE_UUID) {
        append(&l, " bytes="); number(&l, v->len);
        if (v->desc != XW_NO_DESC) append(&l, " ool");
    }
    emit(&l);
}

static int inspect_params(const xw_value *params, unsigned seq) {
    xw_dict_iter iter;
    if (xw_dict_iter_init_v(params, &iter) != XW_OK || iter.remaining > MAX_FIELDS) return 0;
    unsigned seen = 0;
    const char *key; xw_value v; int r;
    while ((r = xw_dict_next(&iter, &key, &v)) == 1) {
        enum field f = HOST;
        while (f < OTHER && !equal(key, param_names[f])) ++f;
        if (seq) field_line(seq, param_names[f], &v, f);
        if (f == OTHER) continue;
        if (seen & (1u << f)) return 0;
        seen |= 1u << f;
        if (f == HOST && (v.type != XW_TYPE_STRING || v.len < 2)) return 0;
        if (f >= FLAGS && f <= PROTOCOLS && (v.type != XW_TYPE_UINT64 || v.u64 > UINT32_MAX)) return 0;
    }
    return r == 0 && (seen & (1u << HOST));
}

static int capture(xw_reader *request, xw_builder *reply, void *unused) {
    (void)reply; (void)unused;
    unsigned seq = receipts < MAX_RECEIPTS ? ++receipts : 0;
    unsigned seen = 0;
    const char *command = "other", *key;
    uint64_t id = 0;
    int valid = 0, gai = 0, stop = 0;
    xw_dict_iter iter;
    if (xw_dict_iter_init(request, &iter) == XW_OK && iter.remaining <= MAX_FIELDS) {
        xw_value v; int r;
        valid = 1;
        while ((r = xw_dict_next(&iter, &key, &v)) == 1) {
            unsigned bit;
            if (equal(key, "command")) {
                bit = 1;
                gai = string_is(&v, "getaddrinfo"); stop = string_is(&v, "stop");
                command = gai ? "getaddrinfo" : stop ? "stop" : "other";
                if (v.type != XW_TYPE_STRING) valid = 0;
            } else if (equal(key, "id")) {
                bit = 2;
                if (v.type == XW_TYPE_UINT64) id = v.u64;
                else valid = 0;
            } else if (equal(key, "params")) {
                bit = 4;
                if (!inspect_params(&v, seq)) valid = 0;
            } else {
                if (seq) field_line(seq, "other-envelope", &v, OTHER);
                continue;
            }
            if (seen & bit) valid = 0;
            seen |= bit;
        }
        valid = valid && r == 0 && (seen & 3) == 3 && (!gai || (seen & 4)) && !(stop && (seen & 4));
    }
    if (seq) {
        struct line l = {0};
        append(&l, "[dnssd-capture] seq="); number(&l, seq);
        append(&l, " command="); append(&l, command); append(&l, " id="); number(&l, id);
        append(&l, valid ? " decision=unsupported" : " decision=bad-param");
        append(&l, " records=0"); emit(&l);
    }
    /* svchost's nonzero return contract produces an INT64 `error` on the
     * request's reply port. In particular, zero would ACK an active query. */
    return valid ? UNSUPPORTED : BAD_PARAM;
}

/* Only capture.mk redirects daemons.c's svchost_init call to this wrapper. */
int netprobe_dnssd_capture_init(void) {
    int r = svchost_init();
    const char *arm = lsk_getenv("IOSWINE_NET_FIXTURE_PROBE");
    if (r || !equal(lsk_getenv("IOSWINE_DNSSD_CAPTURE"), "1") ||
        !(equal(arm, "urlsession") || equal(arm, "urlsession-trusted"))) return r;
    if (g_ipc_trace || svchost_lookup_port(DNS_SERVICE)) return r;
    r = service_register(DNS_SERVICE, capture);
    if (!r) {
        static const char receipt[] = "[dnssd-capture] registered reject-only service\n";
        sys_write(2, receipt, sizeof(receipt) - 1);
    }
    return r;
}
