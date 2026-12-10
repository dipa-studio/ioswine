/* Replay synthetic commands through the actual svchost parser and reply code.
 * Only bootstrap publication and the Mach namespace are stubbed. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "svchost.h"

#define SERVICE "com.apple.dnssd.service"
int netprobe_dnssd_capture_init(void);
int g_ipc_trace;
static unsigned next_port = 100;
const char *lsk_getenv(const char *key) { return getenv(key); }
mach_port_t ipc_task_self(void) { return 1; }
mach_port_t ipc_mach_reply_port(void) { return next_port++; }
mach_port_name_t ipc_svchost_port_create(void) { return next_port++; }
struct ipc_port *ipc_port_from_name(mach_port_name_t name) { (void)name; return NULL; }
int ipc_port_deallocate(mach_port_t task, mach_port_name_t name) { (void)task; (void)name; return 0; }
int ipc_port_destroy(mach_port_t task, mach_port_name_t name) { (void)task; (void)name; return 0; }

int ipc_msg(void *msg, uint64_t option, uint32_t send_size, uint32_t rcv_size,
            mach_port_name_t rcv_name, uint32_t timeout, mach_port_name_t notify,
            void *scatter, uint32_t scatter_size) {
    (void)option; (void)timeout; (void)notify; (void)scatter; (void)scatter_size;
    uint8_t body[64]; xw_builder b; xw_envelope e; uint32_t written;
    assert(!xw_envelope_parse(msg,send_size,&e));
    assert(e.id == 0x100000cc && e.remote == SVCHOST_BOOTSTRAP_PORT && e.local == rcv_name);
    assert(!xw_builder_init(&b,body,sizeof(body)) && !xw_dict_begin(&b));
    assert(!xw_dict_add_int64(&b,"error",0) && !xw_dict_end(&b));
    assert(!xw_envelope_build_reply(&e,msg,rcv_size,body,b.len,NULL,0,&written));
    return 0;
}

enum sample { LOCAL, OTHER, STOP, WRONG_ID, EXTRA_ID, WRONG_FLAGS, EXTRA_HOST, MISSING, OOL_DATA };

static void replay(enum sample sample, uint64_t id, int oneway, int64_t expected) {
    uint8_t wire[2048], body[1536], reply[256];
    xw_builder b;
    assert(!xw_builder_init(&b, body, sizeof(body)) && !xw_dict_begin(&b));
    assert(!xw_dict_add_string(&b, "command", sample == STOP ? "stop" : "getaddrinfo"));
    if (sample == WRONG_ID) assert(!xw_dict_add_int64(&b, "id", id));
    else assert(!xw_dict_add_uint64(&b, "id", id));
    if (sample == EXTRA_ID) assert(!xw_dict_add_uint64(&b, "id", id));
    if (sample != STOP && sample != MISSING) {
        assert(!xw_dict_add_dict_begin(&b, "params"));
        assert(!xw_dict_add_string(&b, "hostname", sample == OTHER ? "PRIVATE-NAME" : "localhost"));
        if (sample == EXTRA_HOST) assert(!xw_dict_add_string(&b, "hostname", "localhost"));
        assert(!xw_dict_add_uint64(&b, "flags", sample == WRONG_FLAGS ? UINT64_MAX : 16));
        assert(!xw_dict_add_uint64(&b, "interface_index", 0));
        assert(!xw_dict_add_uint64(&b, "protocols", 3));
        assert(!xw_dict_add_string(&b, "service_scheme", "https"));
        assert(!xw_dict_add_bool(&b, "use_cache_only", 1));
        assert(!xw_dict_add_string(&b, "PRIVATE-KEY", "PRIVATE-VALUE"));
        if (sample == OOL_DATA) assert(!xw_dict_add_data_ool(&b, "validation_data", 8192, 123, XW_MSG_TYPE_COPY_SEND));
        assert(!xw_dict_end(&b));
    }
    assert(!xw_dict_end(&b));

    /* Reuse the wire library to lay out any descriptors, then supply a
     * connection request header in place of its outgoing reply header. */
    xw_envelope src = {.local=svchost_lookup_port(SERVICE)}; uint32_t size, reply_size;
    assert(!xw_envelope_build_reply(&src, wire, sizeof(wire), body, b.len, b.descs, b.ndescs, &size));
    mach_msg_header_t *h = (void *)wire;
    h->msgh_bits = (h->msgh_bits & XW_MSGH_BITS_COMPLEX) |
        MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, oneway ? 0 : MACH_MSG_TYPE_MAKE_SEND_ONCE);
    h->msgh_id = oneway ? 0x10000000 : 0x40000000;
    h->msgh_local_port = oneway ? 0 : 78;
    assert(svchost_process_msg(h, size, reply, sizeof(reply), &reply_size));
    if (oneway) { assert(!reply_size); return; }
    xw_reader rd; xw_value v; xw_envelope result;
    assert(!xw_envelope_parse(reply,reply_size,&result));
    assert(result.id == SVCHOST_REPLY_MSGH_ID && result.remote == 78 && !result.ndescs);
    assert(!xw_reader_init(&rd,result.payload,result.payload_len,result.descs,result.ndescs));
    xw_dict_iter it; const char *key;
    assert(!xw_dict_iter_init(&rd,&it) && it.remaining == 1);
    assert(xw_dict_next(&it,&key,&v) == 1 && !strcmp(key,"error"));
    assert(v.type == XW_TYPE_INT64 && v.i64 == expected);
}

int main(void) {
    unsetenv("IOSWINE_DNSSD_CAPTURE");
    setenv("IOSWINE_NET_FIXTURE_PROBE","urlsession",1);
    assert(!netprobe_dnssd_capture_init() && !svchost_lookup_port(SERVICE));
    setenv("IOSWINE_DNSSD_CAPTURE","10",1);
    assert(!netprobe_dnssd_capture_init() && !svchost_lookup_port(SERVICE));
    setenv("IOSWINE_DNSSD_CAPTURE","1",1);
    setenv("IOSWINE_NET_FIXTURE_PROBE","numeric",1);
    assert(!netprobe_dnssd_capture_init() && !svchost_lookup_port(SERVICE));
    setenv("IOSWINE_NET_FIXTURE_PROBE","urlsession",1);
    g_ipc_trace = 1;
    assert(!netprobe_dnssd_capture_init() && !svchost_lookup_port(SERVICE));
    g_ipc_trace = 0;
    assert(!netprobe_dnssd_capture_init() && svchost_lookup_port(SERVICE));
    unsigned allocated = next_port;
    assert(!netprobe_dnssd_capture_init() && allocated == next_port);

    FILE *log = tmpfile(); assert(log);
    int saved = dup(2); assert(saved >= 0 && dup2(fileno(log),2) == 2);
    replay(LOCAL, 77, 0, -65544); replay(LOCAL, 77, 0, -65544);
    replay(STOP, 77, 0, -65544); replay(STOP, 77, 1, 0);
    replay(OTHER, 78, 0, -65544); replay(OOL_DATA, 79, 0, -65544);
    replay(WRONG_ID, 31, 0, -65540); replay(EXTRA_ID, 32, 0, -65540);
    replay(WRONG_FLAGS, 33, 0, -65540); replay(EXTRA_HOST, 34, 0, -65540);
    replay(MISSING, 35, 0, -65540);
    for (int i=0; i<8; ++i) replay(LOCAL, 80, 0, -65544);
    assert(dup2(saved,2) == 2); close(saved); rewind(log);
    char output[16384]; size_t n = fread(output,1,sizeof(output)-1,log);
    assert(feof(log)); output[n] = 0; fclose(log);
    assert(!strstr(output,"PRIVATE") && !strstr(output,"seq=13"));
    assert(strstr(output,"seq=2 command=getaddrinfo id=77 decision=unsupported records=0"));
    assert(strstr(output,"seq=4 command=stop id=77"));
    assert(strstr(output,"key=hostname type=36864 match=localhost") && strstr(output,"key=hostname type=36864 match=other"));
    assert(strstr(output,"key=flags type=16384 value=16") && strstr(output,"key=validation_data type=32768 bytes=8192 ool"));
    puts("PASS: optional registration, typed rejection, repeated IDs, stop/one-way, malformed input and bounded redacted capture");
}
