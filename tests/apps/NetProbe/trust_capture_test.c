/* Native host regression for registration, metadata redaction and CFError reply. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "svchost.h"

int netprobe_trust_capture_init(void);
int g_ipc_trace;
static const char *enabled, *arm = "trust-ca";
static mach_port_name_t existing;
static svchost_handler_t registered;

const char *lsk_getenv(const char *key) {
    return !strcmp(key, "IOSWINE_TRUST_CAPTURE") ? enabled : arm;
}
int svchost_init(void) { return 0; }
mach_port_name_t svchost_lookup_port(const char *name) {
    assert(!strcmp(name, "com.apple.trustd"));
    return existing;
}
int svchost_register(const char *name, svchost_handler_t f, void *ctx, mach_port_name_t *port) {
    assert(!strcmp(name, "com.apple.trustd") && !ctx && !port && !registered);
    registered = f;
    return 0;
}

static void send_test(uint64_t operation, int online) {
    uint8_t data[4096], out[256];
    xw_builder b, reply;
    assert(!xw_builder_init(&b, data, sizeof(data)) && !xw_dict_begin(&b));
    assert(!xw_dict_add_uint64(&b, "operation", operation));
    assert(!xw_dict_add_array_begin(&b, "certificates"));
    assert(!xw_add_data(&b, "PRIVATE-CERT", 12));
    if (!operation) assert(!xw_add_data_ool(&b, 9000, 0xdead, XW_MSG_TYPE_COPY_SEND));
    assert(!xw_array_end(&b));
    assert(!xw_dict_add_array_begin(&b, "policies") && !xw_array_begin(&b));
    assert(!xw_add_string(&b, operation ? "1.2.840.113635.100.1.3.1++sslServer" : "PRIVATE-OID"));
    assert(!xw_dict_begin(&b));
    assert(!xw_dict_add_string(&b, "SSLHostname", "PRIVATE-HOST"));
    if (!operation) assert(!xw_dict_add_string(&b, "PRIVATE-KEY", "PRIVATE-VALUE"));
    else if (online) {
        assert(!xw_dict_add_array_begin(&b, "KeyUsage"));
        assert(!xw_add_int64(&b, 1) && !xw_add_int64(&b, 0) && !xw_array_end(&b));
    } else assert(!xw_dict_add_bool(&b, "NoNetworkAccess", 0));
    assert(!xw_dict_end(&b) && !xw_array_end(&b) && !xw_array_end(&b));
    assert(!xw_dict_add_double(&b, "verifyDate", 123456));
    if (operation) {
        assert(!xw_dict_add_bool(&b, "keychainsAllowed", 1));
        assert(!xw_dict_add_uint64(&b, "attribution", 0));
    } else {
        assert(!xw_dict_add_string(&b, "eventName", "PRIVATE-EVENT"));
        assert(!xw_dict_add_dict_begin(&b, "eventAttributes"));
        assert(!xw_dict_add_string(&b, "PRIVATE-METADATA-KEY", "PRIVATE-EVENT-VALUE"));
        assert(!xw_dict_end(&b));
    }
    assert(!xw_dict_end(&b));
    xw_reader rd;
    assert(!xw_reader_init(&rd, data, b.len, b.descs, b.ndescs));
    assert(!xw_builder_init(&reply, out, sizeof(out)) && !registered(&rd, &reply, NULL));
    assert(!xw_reader_init(&rd, out, reply.len, NULL, 0));
    xw_value error, value;
    assert(xw_dict_find(&rd, "result", &value) == XW_ERR_NOT_FOUND);
    assert(!xw_dict_find(&rd, "error", &error) && error.type == XW_TYPE_DICTIONARY);
    assert(!xw_dict_find_v(&error, "code", &value) && value.type == XW_TYPE_INT64 && value.i64 == -4);
    assert(!xw_dict_find_v(&error, "domain", &value) && value.type == XW_TYPE_STRING &&
           !strcmp((const char *)value.ptr, "NSOSStatusErrorDomain"));
}

int main(void) {
    assert(!netprobe_trust_capture_init() && !registered);
    enabled = "10";
    assert(!netprobe_trust_capture_init() && !registered);
    enabled = "1";
    arm = "other";
    assert(!netprobe_trust_capture_init() && !registered);
    arm = "trust-ca"; g_ipc_trace = 1;
    assert(netprobe_trust_capture_init() != 0 && !registered);
    g_ipc_trace = 0; existing = 55;
    assert(netprobe_trust_capture_init() != 0 && !registered);
    existing = 0;
    assert(!netprobe_trust_capture_init() && registered);

    FILE *log = tmpfile(); assert(log);
    int original = dup(2); assert(original >= 0 && dup2(fileno(log), 2) == 2);
    for (int i = 0; i < 10; i++) send_test(i < 2 ? 8 : 0, i == 0);
    assert(dup2(original, 2) == 2); close(original);
    rewind(log);
    char contents[16384]; size_t n = fread(contents, 1, sizeof(contents)-1, log);
    assert(feof(log)); contents[n] = 0; fclose(log);
    assert(!strstr(contents, "PRIVATE") && !strstr(contents, "123456"));
    assert(strstr(contents, "begin evaluate") && strstr(contents, "begin other"));
    assert(strstr(contents, "bytes=9000 ool") && strstr(contents, "key=SSLHostname") && strstr(contents, "key=other"));
    assert(strstr(contents, "key=eventName") && strstr(contents, "key=eventAttributes"));
#ifdef NETPROBE_TYPED_CAPTURE
    assert(strstr(contents, "decoder=6\n[trust-capture] policy-shape KeyUsage=int64-array NoNetworkAccess=absent"));
    assert(strstr(contents, "decoder=6\n[trust-capture] policy-shape KeyUsage=absent NoNetworkAccess=bool"));
#endif
    unsigned count = 0;
    for (char *p = contents; (p = strstr(p, "[trust-capture] end\n")); p++) count++;
    assert(count == 8);
    puts("trust capture: opt-in, unknown operation, redaction, inline/OOL, log budget and fail-closed reply OK");
}
