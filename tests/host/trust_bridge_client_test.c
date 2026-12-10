/* Host test for the promoted libsystem_kernel/src/ trust-bridge client.
 * Compiles unpatched libsystem_kernel/src/{ipc,trust_bridge,xpcwire,daemons,svchost,launchd,dnssd,iflist}.c
 * with IOSWINE_TRUST_SOCK (no bridge.mk patches). */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <assert.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <arpa/inet.h>
#include "ipc.c"
#include "daemons.h"
#include "dnssd.h"

#define UNUSED(fn) \
    int fn(const mach_msg_header_t *h, uint32_t n, uint8_t *b, uint32_t c, uint32_t *l) { \
        (void)h; (void)n; (void)b; (void)c; (void)l; abort(); \
    }
UNUSED(bks_display_process_msg)
UNUSED(iokit_process_msg)
UNUSED(hidsys_process_msg)
UNUSED(notifyd_process_msg)
int hidsys_is_enabled(void) { return 0; }
void fakeboard_note_w00t(uint32_t s, uint32_t e) { (void)s; (void)e; }
int fakeboard_next_callout(uint8_t *b, uint32_t c, uint32_t *l, uint32_t *i) {
    (void)b; (void)c; (void)l; (void)i; return 0;
}
void snapshot_init(void) {}
void carender_init(void) {}
int cfprefsd_init(void) { return KERN_SUCCESS; }
int notifyd_init(void) { return KERN_SUCCESS; }
int mg_init(void) { return KERN_SUCCESS; }
int secitem_init(void) { return KERN_SUCCESS; }
int containermanager_init(void) { return KERN_SUCCESS; }
int audiosession_init(void) { return KERN_SUCCESS; }
int lsd_init(void) { return KERN_SUCCESS; }
int audio_remoteio_init(void) { return KERN_SUCCESS; }
uint64_t _mach_absolute_time(void) {
    struct timespec t;
    assert(!clock_gettime(CLOCK_MONOTONIC, &t));
    return (uint64_t)t.tv_sec * 1000000000ULL + (uint64_t)t.tv_nsec;
}
int _mach_timebase_info(uint32_t *t) { t[0] = t[1] = 1; return 0; }
int _mach_vm_allocate(uint32_t task, uint64_t *a, uint64_t n, int flags) {
    (void)task; (void)flags;
    *a = (uintptr_t)calloc(1, n);
    return !*a;
}
int _mach_vm_deallocate(uint32_t task, uint64_t a, uint64_t n) {
    (void)task; (void)n;
    free((void *)(uintptr_t)a);
    return 0;
}
const char *lsk_getenv(const char *name) { return getenv(name); }

enum {
    FIXTURE_DATA = 20491,
    INLINE = 6172,
    MESSAGE_CAP = 32768,
    RCV_OPTS = MACH_RCV_MSG | MACH_RCV_TIMEOUT | (4u << 24)
};

static mach_port_t receiver(void) {
    mach_port_t r;
    assert(!ipc_port_allocate(0, MACH_PORT_RIGHT_RECEIVE, &r));
    return r;
}

static void receive(mach_port_t p, uint8_t *m, uint32_t cap) {
    uint64_t name = (uint64_t)p << 32;
    uint32_t initial = cap > 4096 ? 4096 : cap;
    int kr = ipc_msg2(m, RCV_OPTS | MACH_RCV_LARGE, 0, 0, 0, name, initial, 12000);
    if (kr == MACH_RCV_TOO_LARGE) {
        uint32_t needed = ((mach_msg_header_t *)m)->msgh_size;
        assert(needed > initial && needed <= cap);
        kr = ipc_msg2(m, RCV_OPTS, 0, 0, 0, name, needed, 0);
    }
    assert(!kr);
}

static mach_port_t bootstrap_lookup(const char *name) {
    uint8_t m[512] __attribute__((aligned(8)));
    mach_msg_header_t *h = (void *)m;
    mach_port_t r = receiver();
    xw_builder b;
    assert(!xw_builder_init(&b, m + sizeof(*h), sizeof(m) - sizeof(*h)) && !xw_dict_begin(&b));
    assert(!xw_dict_add_string(&b, "name", name) && !xw_dict_add_uint64(&b, "type", 6) &&
           !xw_dict_add_uint64(&b, "handle", 0) && !xw_dict_add_uint64(&b, "flags", 0) &&
           !xw_dict_end(&b));
    *h = (mach_msg_header_t){
        .msgh_size = sizeof(*h) + b.len,
        .msgh_bits = MACH_MSGH_BITS(19, 21),
        .msgh_remote_port = 0x203,
        .msgh_local_port = r,
        .msgh_id = XW_MSGH_ID_XPC | LAUNCHD_ROUTINE_XPC_LOOKUP
    };
    assert(!ipc_msg(m, MACH_SEND_MSG, h->msgh_size, 0, 0, 0, 0, NULL, 0));
    receive(r, m, sizeof(m));
    xw_envelope env;
    assert(!xw_envelope_parse(h, h->msgh_size, &env));
    ipc_port_destroy(0, r);
    if (!env.ndescs) {
        xw_reader rd;
        xw_value error;
        assert(!xw_reader_init(&rd, env.payload, env.payload_len, NULL, 0));
        assert(!xw_dict_find(&rd, "error", &error) && error.type == XW_TYPE_INT64 && error.i64 == 124);
        return MACH_PORT_NULL;
    }
    assert(env.ndescs == 1);
    return (mach_port_t)env.descs[0].obj;
}

static void fixture(struct trust_bridge_frame *f, int request, unsigned token, unsigned form) {
    static const uint8_t pad[INLINE] = { 0xaf };
    xw_builder b;
    assert(!xw_builder_init(&b, f->bytes, TRUST_BRIDGE_MAX) && !xw_dict_begin(&b));
    if (request) assert(!xw_dict_add_uint64(&b, "operation", 8));
    else if (form) assert(!xw_dict_add_int64(&b, "result", 5));
    else assert(!xw_dict_add_dict_begin(&b, "error") &&
                !xw_dict_add_string(&b, "domain", "NSOSStatusErrorDomain") &&
                !xw_dict_add_int64(&b, "code", -4) && !xw_dict_end(&b));
    assert(!xw_dict_add_uint64(&b, "fixture-token", token));
    if (form >= 2) {
        assert(!xw_dict_add_data_ool(&b, "fixture-memory", FIXTURE_DATA, 1, 17));
        assert(!xw_dict_add_data(&b, "padding-a", pad, INLINE) &&
               !xw_dict_add_data(&b, "padding-b", pad, INLINE) &&
               !xw_dict_add_data(&b, "padding-c", pad, INLINE));
    }
    assert(!xw_dict_add_data(&b, "fixture-padding", pad, INLINE) && !xw_dict_end(&b));
    f->count = b.ndescs;
    f->cpx = b.len;
    f->msgid = request ? TRUST_BRIDGE_CALL : XW_MSGH_ID_XPC_REPLY;
    f->ool = form & 1;
    assert(trust_bridge_inspect(f, request));
    if (f->count) memset(f->bytes + f->cpx, (uint8_t)token, FIXTURE_DATA);
}

static void submit_native(struct trust_bridge_frame *f, mach_msg_header_t header) {
    uint8_t m[MESSAGE_CAP] __attribute__((aligned(8)));
    mach_msg_header_t *h = (void *)m;
    *h = header;
    h->msgh_id = f->msgid;
    h->msgh_size = sizeof(*h) + (f->count || f->ool ? 4 : 0) + 12 * f->count + (f->ool ? 16 : f->cpx);
    assert(h->msgh_size <= sizeof(m) && trust_bridge_materialize(f, h));
    if (f->count || f->ool) h->msgh_bits |= MACH_MSGH_BITS_COMPLEX;
    uint64_t bits_size = ((uint64_t)h->msgh_size << 32) | h->msgh_bits;
    uint64_t ports = ((uint64_t)h->msgh_local_port << 32) | h->msgh_remote_port;
    uint64_t msgid = (uint64_t)f->msgid << 32;
    assert(!ipc_msg2(h, MACH_SEND_MSG, bits_size, ports, msgid, f->count + f->ool, 0, 0));
}

static uint32_t audit(const mach_msg_header_t *h, uint32_t uid) {
    const uint32_t *w = (const void *)((const uint8_t *)h + ((h->msgh_size + 3) & ~3u));
    assert(w[1] == 60 && w[3] == uid && w[4] == uid && w[5] == uid && w[6] == uid &&
           w[7] == uid && w[8] == uid && w[9] == uid);
    assert(w[0] == 0 && w[10] > 1 && !w[11] && w[12] == 1);
    fprintf(stderr, "audit uid=%u pid=%u\n", uid, w[10]);
    return w[10];
}

static mach_port_t client_conn;
static int expect_error;

static void *client_request(void *arg) {
    unsigned form = (uintptr_t)arg;
    mach_port_t r = receiver(), reply = r;
    int disp = MACH_MSG_TYPE_MAKE_SEND_ONCE;
    if (form & 1) {
        assert(!ipc_port_extract_right(0, r, disp, &reply, &disp));
        assert(disp == 18);
    }
    struct trust_bridge_frame *f = trust_bridge_alloc(), *expected = trust_bridge_alloc();
    assert(f && expected);
    fixture(f, 1, form + 11, form);
    submit_native(f, (mach_msg_header_t){
        .msgh_remote_port = client_conn,
        .msgh_local_port = reply,
        .msgh_bits = MACH_MSGH_BITS(19, disp)
    });
    uint8_t m[MESSAGE_CAP] __attribute__((aligned(8)));
    mach_msg_header_t *h = (void *)m;
    receive(r, m, sizeof(m));
    assert(h->msgh_id == XW_MSGH_ID_XPC_REPLY && !h->msgh_remote_port &&
           MACH_MSGH_BITS_LOCAL(h->msgh_bits) == 18);
    if (!expect_error) assert(audit(h, 282) != (uint32_t)getpid());
    assert(trust_bridge_flatten(h, f, 0));
    if (expect_error) trust_bridge_error(expected);
    else fixture(expected, 0, form + 11, form);
    assert(f->ool == expected->ool && f->count == expected->count && f->total == expected->total &&
           !memcmp(f->bytes, expected->bytes, f->total));
    mach_port_status_t st;
    uint32_t cnt = sizeof(st) / 4;
    assert(!ipc_port_get_attributes(0, r, MACH_PORT_RECEIVE_STATUS, &st, &cnt) &&
           !st.mps_sorights && !st.mps_msgcount);
    ipc_port_destroy(0, r);
    trust_bridge_free(f);
    trust_bridge_free(expected);
    return NULL;
}

static void send_local_reject(uint64_t op, int with_audit_token) {
    mach_port_t r = receiver();
    struct trust_bridge_frame *f = trust_bridge_alloc(), *expected = trust_bridge_alloc();
    assert(f && expected);
    xw_builder b;
    assert(!xw_builder_init(&b, f->bytes, TRUST_BRIDGE_MAX) && !xw_dict_begin(&b));
    assert(!xw_dict_add_uint64(&b, "operation", op));
    if (op != 8) {
        assert(!xw_dict_add_string(&b, "eventName", "com.apple.security.tls") &&
               !xw_dict_add_dict_begin(&b, "eventAttributes") && !xw_dict_end(&b));
    }
    if (with_audit_token) {
        static const uint8_t tok[32] = { 1 };
        assert(!xw_dict_add_data(&b, "auditToken", tok, sizeof(tok)));
    }
    assert(!xw_dict_end(&b));
    f->count = 0;
    f->ool = 0;
    f->cpx = b.len;
    f->total = b.len;
    f->msgid = TRUST_BRIDGE_CALL;
    assert(!trust_bridge_inspect(f, 1));
    assert(trust_bridge_unsupported_op(f) == (op != 8 && !with_audit_token));
    submit_native(f, (mach_msg_header_t){
        .msgh_remote_port = client_conn,
        .msgh_local_port = r,
        .msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE)
    });
    uint8_t m[MESSAGE_CAP] __attribute__((aligned(8)));
    mach_msg_header_t *h = (void *)m;
    receive(r, m, sizeof(m));
    assert(h->msgh_id == XW_MSGH_ID_XPC_REPLY && !h->msgh_remote_port &&
           MACH_MSGH_BITS_LOCAL(h->msgh_bits) == 18);
    assert(trust_bridge_flatten(h, f, 0));
    trust_bridge_error(expected);
    assert(f->ool == expected->ool && f->count == expected->count && f->total == expected->total &&
           !memcmp(f->bytes, expected->bytes, f->total));
    mach_port_status_t st;
    uint32_t cnt = sizeof(st) / 4;
    assert(!ipc_port_get_attributes(0, r, MACH_PORT_RECEIVE_STATUS, &st, &cnt) &&
           !st.mps_sorights && !st.mps_msgcount);
    ipc_port_destroy(0, r);
    trust_bridge_free(f);
    trust_bridge_free(expected);
}

/* Admit a burst before any worker can dequeue it. This exercises the real
 * inbox qlimit as well as the pending counter and send-once reply rights. */
static void concurrent_enqueue(void) {
    mach_port_t replies[17];
    for (unsigned i = 0; i < 17; ++i) replies[i] = receiver();
    mach_msg_header_t h = { .msgh_bits = MACH_MSGH_BITS(19, 21), .msgh_size = sizeof(h),
        .msgh_remote_port = client_conn, .msgh_id = TRUST_BRIDGE_CALL };
    ipc_lock();
    for (unsigned i = 0; i < 17; ++i) {
        h.msgh_local_port = replies[i];
        int rc = ipc_send_locked(&h, sizeof(h), MACH_SEND_MSG);
        assert(rc == (i == 16 ? MACH_SEND_NO_BUFFER : 0));
    }
    assert(g_trust_pending == 16);
    int64_t now = trust_bridge_now();
    for (struct ipc_kmsg *k = ipc_port_from_name(g_trust_inbox)->queue_head; k; k = k->next) {
        assert(k->trust_frame && k->trust_frame->deadline <= now + TRUST_BRIDGE_EXCHANGE_MS);
        assert(k->trust_frame->deadline > now);
    }
    ipc_unlock();
    for (unsigned i = 0; i < 16; ++i) {
        uint8_t m[512] __attribute__((aligned(8)));
        receive(replies[i], m, sizeof(m));
        assert(((mach_msg_header_t *)m)->msgh_id == XW_MSGH_ID_XPC_REPLY);
    }
    for (unsigned i = 0; i < 17; ++i) assert(!ipc_port_destroy(0, replies[i]));
    puts("promoted client: 16 overlapping requests replied; request 17 rejected cleanly");
}

/* A native fixture broker withholds every reply until all four op-8 frames
 * arrive. Reply in reverse order to exercise per-request correlation. */
static void parallel_broker(int listener) {
    int sockets[4];
    struct trust_bridge_frame *frames[4];
    for (unsigned i = 0; i < 4; ++i) {
        sockets[i] = accept(listener, NULL, NULL);
        frames[i] = trust_bridge_alloc();
        assert(sockets[i] >= 0 && frames[i]);
        assert(trust_bridge_read_frame(sockets[i], frames[i], 1, trust_bridge_now() + 5000));
        for (unsigned j = 0; j < i; ++j) assert(frames[j]->id != frames[i]->id);
    }
    for (int i = 3; i >= 0; --i) {
        struct trust_bridge_frame *f = frames[i];
        unsigned form = f->ool + (f->count ? 2 : 0);
        fixture(f, 0, form + 11, form);
        const uint32_t credential[] = {htonl(0x54504931), htonl(getpid())};
        assert(write(sockets[i], credential, sizeof(credential)) == sizeof(credential));
        assert(trust_bridge_write_frame(sockets[i], f, trust_bridge_now() + 5000));
        close(sockets[i]);
        trust_bridge_free(f);
    }
}

/* Helpers for building DER-encoded Apple der_plist `details` blobs in tests. */
struct der_buf {
    uint8_t *data;
    size_t len;
    size_t cap;
};

static void der_push(struct der_buf *d, uint8_t b) {
    assert(d->len < d->cap);
    d->data[d->len++] = b;
}

static void der_push_bytes(struct der_buf *d, const void *p, size_t n) {
    assert(n <= d->cap - d->len);
    if (n) memcpy(d->data + d->len, p, n);
    d->len += n;
}

static void der_wrap_tlv(struct der_buf *out, uint8_t tag, const uint8_t *body, size_t len) {
    der_push(out, tag);
    if (len < 128u) {
        der_push(out, (uint8_t)len);
    } else if (len <= 0xffu) {
        der_push(out, 0x81u);
        der_push(out, (uint8_t)len);
    } else if (len <= 0xffffu) {
        der_push(out, 0x82u);
        der_push(out, (uint8_t)(len >> 8));
        der_push(out, (uint8_t)len);
    } else {
        assert(len <= 0xffffffu);
        der_push(out, 0x83u);
        der_push(out, (uint8_t)(len >> 16));
        der_push(out, (uint8_t)(len >> 8));
        der_push(out, (uint8_t)len);
    }
    der_push_bytes(out, body, len);
}

static void der_add_pair(struct der_buf *dict_body, const char *key,
                         uint8_t val_tag, const uint8_t *val, size_t val_len) {
    size_t klen = strlen(key);
    size_t pair_cap = klen + val_len + 32u;
    uint8_t *pair_mem = malloc(pair_cap);
    assert(pair_mem);
    struct der_buf pair = { pair_mem, 0, pair_cap };
    der_wrap_tlv(&pair, 0x0Cu, (const uint8_t *)key, klen);
    der_wrap_tlv(&pair, val_tag, val, val_len);
    der_wrap_tlv(dict_body, 0x30u, pair.data, pair.len);
    free(pair_mem);
}

static void der_add_pair_bool(struct der_buf *dict_body, const char *key, int v) {
    uint8_t b = v ? 0xffu : 0x00u;
    der_add_pair(dict_body, key, 0x01u, &b, 1);
}

static void der_add_pair_str(struct der_buf *dict_body, const char *key, const char *s) {
    der_add_pair(dict_body, key, 0x0Cu, (const uint8_t *)s, strlen(s));
}

static void capture_log_reply(const struct trust_bridge_frame *f, char *out, size_t cap) {
    int pfd[2];
    assert(pipe(pfd) == 0);
    int saved = dup(STDERR_FILENO);
    assert(saved >= 0 && dup2(pfd[1], STDERR_FILENO) == STDERR_FILENO);
    close(pfd[1]);
    trust_bridge_log_reply(f);
    assert(dup2(saved, STDERR_FILENO) == STDERR_FILENO);
    close(saved);
    size_t total = 0;
    ssize_t r;
    while (total + 1 < cap && (r = read(pfd[0], out + total, cap - 1 - total)) > 0) {
        total += (size_t)r;
    }
    close(pfd[0]);
    out[total] = '\0';
}

static void build_der_reply_frame(struct trust_bridge_frame *f, int64_t result,
                                  const uint8_t *der, uint32_t der_len) {
    xw_builder b;
    assert(!xw_builder_init(&b, f->bytes, TRUST_BRIDGE_MAX) && !xw_dict_begin(&b));
    assert(!xw_dict_add_int64(&b, "result", result));
    if (der_len > 16384u) {
        assert(!xw_dict_add_data_ool(&b, "details", der_len, 1, 17));
    } else {
        assert(!xw_dict_add_data(&b, "details", der, der_len));
    }
    assert(!xw_dict_end(&b));
    f->id = 1;
    f->msgid = XW_MSGH_ID_XPC_REPLY;
    f->ool = 0;
    f->count = b.ndescs;
    f->cpx = b.len;
    assert(trust_bridge_inspect(f, 0));
    if (der_len > 16384u) {
        assert(f->count == 1 && f->cpx + der_len <= TRUST_BRIDGE_MAX);
        memcpy(f->bytes + f->cpx, der, der_len);
    }
}

static void test_der_details_parser(void) {
    struct trust_bridge_frame *f = trust_bridge_alloc();
    assert(f);
    char out[512];

    /* 1. Hand-built DER [{ "SSLHostname": false }, {}, { "AnchorTrusted": false }] */
    {
        uint8_t d0_mem[128], d2_mem[128], arr_mem[512], outer_mem[512];
        struct der_buf d0 = { d0_mem, 0, sizeof(d0_mem) };
        struct der_buf d2 = { d2_mem, 0, sizeof(d2_mem) };
        struct der_buf arr = { arr_mem, 0, sizeof(arr_mem) };
        struct der_buf outer = { outer_mem, 0, sizeof(outer_mem) };
        der_add_pair_bool(&d0, "SSLHostname", 0);
        der_add_pair_bool(&d2, "AnchorTrusted", 0);
        der_wrap_tlv(&arr, 0x31u, d0.data, d0.len);
        der_wrap_tlv(&arr, 0x31u, NULL, 0); /* empty dict {} */
        der_wrap_tlv(&arr, 0x31u, d2.data, d2.len);
        der_wrap_tlv(&outer, 0x30u, arr.data, arr.len);

        build_der_reply_frame(f, 5, outer.data, (uint32_t)outer.len);
        capture_log_reply(f, out, sizeof(out));
        assert(!strcmp(out, "[trust-bridge] op=8 result=5 checks=AnchorTrusted,SSLHostname\n"));

        /* Trusted results (1, 4) stay silent even with DER details. */
        build_der_reply_frame(f, 1, outer.data, (uint32_t)outer.len);
        capture_log_reply(f, out, sizeof(out));
        assert(out[0] == '\0');
        build_der_reply_frame(f, 4, outer.data, (uint32_t)outer.len);
        capture_log_reply(f, out, sizeof(out));
        assert(out[0] == '\0');

        /* Every truncated prefix 0..outer.len-1 must fail safely and print no checks=. */
        for (size_t cut = 0; cut < outer.len; ++cut) {
            build_der_reply_frame(f, 5, outer.data, (uint32_t)cut);
            capture_log_reply(f, out, sizeof(out));
            assert(!strcmp(out, "[trust-bridge] op=8 result=5\n"));
        }

        /* Trailing byte after valid outer SEQUENCE must be rejected. */
        uint8_t trailing[520];
        memcpy(trailing, outer.data, outer.len);
        trailing[outer.len] = 0x00;
        build_der_reply_frame(f, 5, trailing, (uint32_t)(outer.len + 1));
        capture_log_reply(f, out, sizeof(out));
        assert(!strcmp(out, "[trust-bridge] op=8 result=5\n"));
    }

    /* 2. Mixed allowlisted + secret/PII keys + long-form 0x81/0x82 lengths + various value types */
    {
        uint8_t d0_mem[2048], d1_mem[512], nested_mem[256], arr_mem[4096], outer_mem[4096];
        struct der_buf d0 = { d0_mem, 0, sizeof(d0_mem) };
        struct der_buf d1 = { d1_mem, 0, sizeof(d1_mem) };
        struct der_buf nested = { nested_mem, 0, sizeof(nested_mem) };
        struct der_buf arr = { arr_mem, 0, sizeof(arr_mem) };
        struct der_buf outer = { outer_mem, 0, sizeof(outer_mem) };

        uint8_t big_secret[300];
        memset(big_secret, 'X', sizeof(big_secret)); /* forces 0x82 long-form length */
        uint8_t med_secret[150];
        memset(med_secret, 'Y', sizeof(med_secret)); /* forces 0x81 long-form length */
        uint8_t int_val[2] = { 0x01, 0x02 };
        const char gtime[] = "20261209000000Z";

        der_add_pair(&d0, "LeafCertDER", 0x04u, big_secret, sizeof(big_secret));
        der_add_pair(&d0, "secret.example.com", 0x0Cu, med_secret, sizeof(med_secret));
        der_add_pair(&d0, "NotValidAfter", 0x18u, (const uint8_t *)gtime, sizeof(gtime) - 1);
        der_add_pair(&d0, "ChainLength", 0x02u, int_val, sizeof(int_val));
        der_add_pair_str(&d0, "OAuthToken", "tok_super_secret_12345");
        /* Nested dict at depth 2 containing an allowlisted key */
        der_add_pair_bool(&nested, "WeakHash", 0);
        der_add_pair(&d0, "NestedInfo", 0x31u, nested.data, nested.len);

        der_add_pair_bool(&d1, "NotValidAfter", 0); /* duplicate -> deduplicated */
        der_add_pair_bool(&d1, "Revocation", 0);
        der_add_pair_str(&d1, "AnchorTrustedExtra", "nope"); /* prefix mismatch */

        der_wrap_tlv(&arr, 0x31u, d0.data, d0.len);
        der_wrap_tlv(&arr, 0x0Cu, (const uint8_t *)"skip-non-dict", 13);
        der_wrap_tlv(&arr, 0x31u, d1.data, d1.len);
        der_wrap_tlv(&outer, 0x30u, arr.data, arr.len);

        build_der_reply_frame(f, 5, outer.data, (uint32_t)outer.len);
        capture_log_reply(f, out, sizeof(out));
        assert(!strcmp(out, "[trust-bridge] op=8 result=5 checks=NotValidAfter,ChainLength,Revocation,WeakHash\n"));
        assert(!strstr(out, "secret") && !strstr(out, "LeafCertDER") && !strstr(out, "OAuthToken") &&
               !strstr(out, "AnchorTrustedExtra") && !strstr(out, "NestedInfo"));
    }

    /* 3. OOL XW_TYPE_DATA (> 16384 bytes) with 0x82 and 0x83 long-form DER lengths */
    {
        size_t blob_sz = 70000u; /* > 65535 -> 0x83 3-byte DER length AND > 16384 -> OOL XPC data */
        uint8_t *junk = malloc(blob_sz);
        uint8_t *d0_mem = malloc(blob_sz + 256u);
        uint8_t *arr_mem = malloc(blob_sz + 512u);
        uint8_t *outer_mem = malloc(blob_sz + 512u);
        assert(junk && d0_mem && arr_mem && outer_mem);
        memset(junk, 0x42, blob_sz);
        struct der_buf d0 = { d0_mem, 0, blob_sz + 256u };
        struct der_buf arr = { arr_mem, 0, blob_sz + 512u };
        struct der_buf outer = { outer_mem, 0, blob_sz + 512u };
        der_add_pair(&d0, "BigBlob", 0x04u, junk, blob_sz);
        der_add_pair_bool(&d0, "MissingIntermediate", 0);
        der_wrap_tlv(&arr, 0x31u, d0.data, d0.len);
        der_wrap_tlv(&outer, 0x30u, arr.data, arr.len);

        build_der_reply_frame(f, 5, outer.data, (uint32_t)outer.len);
        capture_log_reply(f, out, sizeof(out));
        assert(!strcmp(out, "[trust-bridge] op=8 result=5 checks=MissingIntermediate\n"));
        free(junk);
        free(d0_mem);
        free(arr_mem);
        free(outer_mem);
    }

    /* 4. >32 dictionaries in outer SEQUENCE: capped at 32 dicts (33rd ignored cleanly) */
    {
        uint8_t arr_mem[2048], outer_mem[2048], d_mem[64];
        struct der_buf arr = { arr_mem, 0, sizeof(arr_mem) };
        struct der_buf outer = { outer_mem, 0, sizeof(outer_mem) };
        for (unsigned i = 0; i < 32; ++i) {
            if (i == 31) {
                struct der_buf d = { d_mem, 0, sizeof(d_mem) };
                der_add_pair_bool(&d, "ValidRoot", 0);
                der_wrap_tlv(&arr, 0x31u, d.data, d.len);
            } else {
                der_wrap_tlv(&arr, 0x31u, NULL, 0);
            }
        }
        /* 33rd dictionary (index 32) must not be walked */
        struct der_buf d32 = { d_mem, 0, sizeof(d_mem) };
        der_add_pair_bool(&d32, "BlackListedLeaf", 0);
        der_wrap_tlv(&arr, 0x31u, d32.data, d32.len);
        der_wrap_tlv(&outer, 0x30u, arr.data, arr.len);

        build_der_reply_frame(f, 5, outer.data, (uint32_t)outer.len);
        capture_log_reply(f, out, sizeof(out));
        assert(!strcmp(out, "[trust-bridge] op=8 result=5 checks=ValidRoot\n"));
    }

    /* 5. Recursion depth cap at 4 (deeply nested SEQUENCE/SET does not overflow stack) */
    {
        uint8_t cur[512], nxt[512];
        struct der_buf inner = { cur, 0, sizeof(cur) };
        der_add_pair_bool(&inner, "WeakKeySize", 0);
        uint8_t set_buf[512];
        struct der_buf sb = { set_buf, 0, sizeof(set_buf) };
        der_wrap_tlv(&sb, 0x31u, inner.data, inner.len);
        /* Wrap in 12 nested 0x30 SEQUENCEs -> depth > 4; WeakKeySize must be skipped safely */
        memcpy(cur, sb.data, sb.len);
        size_t cur_len = sb.len;
        for (unsigned i = 0; i < 12; ++i) {
            struct der_buf nb = { nxt, 0, sizeof(nxt) };
            der_wrap_tlv(&nb, 0x30u, cur, cur_len);
            memcpy(cur, nb.data, nb.len);
            cur_len = nb.len;
        }
        build_der_reply_frame(f, 5, cur, (uint32_t)cur_len);
        capture_log_reply(f, out, sizeof(out));
        assert(!strcmp(out, "[trust-bridge] op=8 result=5\n"));
    }

    /* 6. XW_TYPE_ARRAY fallback path remains functional */
    {
        xw_builder b;
        assert(!xw_builder_init(&b, f->bytes, TRUST_BRIDGE_MAX) && !xw_dict_begin(&b));
        assert(!xw_dict_add_int64(&b, "result", 6));
        assert(!xw_dict_add_array_begin(&b, "details"));
        assert(!xw_dict_begin(&b) && !xw_dict_add_bool(&b, "PinningRequired", 0) && !xw_dict_end(&b));
        assert(!xw_array_end(&b) && !xw_dict_end(&b));
        f->id = 1; f->msgid = XW_MSGH_ID_XPC_REPLY; f->ool = 0; f->count = 0; f->cpx = b.len;
        assert(trust_bridge_inspect(f, 0));
        capture_log_reply(f, out, sizeof(out));
        assert(!strcmp(out, "[trust-bridge] op=8 result=6 checks=PinningRequired\n"));
    }

    /* 7. Explicit malformed / overlong / parent-overrunning DER fuzz vectors */
    static const struct { const uint8_t bytes[24]; uint32_t len; } bad_cases[] = {
        /* empty */
        { {0}, 0 },
        /* 1-byte tag only */
        { {0x30}, 1 },
        /* indefinite length */
        { {0x30, 0x80, 0x00, 0x00}, 4 },
        /* 4-byte overlong length */
        { {0x30, 0x84, 0x00, 0x00, 0x00, 0x01, 0x00}, 7 },
        /* non-canonical short length in 0x81 form */
        { {0x30, 0x81, 0x02, 0x31, 0x00}, 5 },
        /* non-canonical leading zero in 0x82 form */
        { {0x30, 0x82, 0x00, 0x80}, 4 },
        /* outer length overruns buffer */
        { {0x30, 0x7f, 0x31, 0x00}, 4 },
        /* inner SET length overruns outer SEQUENCE */
        { {0x30, 0x04, 0x31, 0x10, 0x30, 0x00}, 6 },
        /* pair SEQUENCE length overruns SET */
        { {0x30, 0x06, 0x31, 0x04, 0x30, 0x09, 0x0c, 0x00}, 8 },
        /* key length overruns pair */
        { {0x30, 0x08, 0x31, 0x06, 0x30, 0x04, 0x0c, 0x20, 0x41, 0x42}, 10 },
        /* value length overruns pair */
        { {0x30, 0x0a, 0x31, 0x08, 0x30, 0x06, 0x0c, 0x01, 0x41, 0x01, 0x05, 0x00}, 12 },
        /* pair with only 1 element (missing value) */
        { {0x30, 0x07, 0x31, 0x05, 0x30, 0x03, 0x0c, 0x01, 0x41}, 9 },
        /* pair with 3 elements (trailing item) */
        { {0x30, 0x0c, 0x31, 0x0a, 0x30, 0x08, 0x0c, 0x01, 0x41, 0x01, 0x01, 0x00, 0x05, 0x00}, 14 },
        /* high-tag-number 0x1f */
        { {0x30, 0x03, 0x1f, 0x01, 0x00}, 5 },
        /* wrong outer tag (0x31 SET instead of 0x30 SEQUENCE) */
        { {0x31, 0x00}, 2 },
    };
    for (unsigned i = 0; i < sizeof(bad_cases) / sizeof(bad_cases[0]); ++i) {
        build_der_reply_frame(f, 5, bad_cases[i].bytes, bad_cases[i].len);
        capture_log_reply(f, out, sizeof(out));
        assert(!strcmp(out, "[trust-bridge] op=8 result=5\n"));
    }

    /* 8. Deterministic PRNG fuzzing (2000 blobs) under ASan/UBSan */
    {
        uint32_t rng = 0x12345678u;
        uint8_t fuzz[96];
        for (unsigned iter = 0; iter < 2000u; ++iter) {
            rng = rng * 1664525u + 1013904223u;
            uint32_t len = rng % (uint32_t)sizeof(fuzz);
            for (uint32_t j = 0; j < len; ++j) {
                rng = rng * 1664525u + 1013904223u;
                fuzz[j] = (uint8_t)(rng >> 24);
            }
            if (len >= 2 && (iter & 1u)) fuzz[0] = 0x30u;
            build_der_reply_frame(f, 5, fuzz, len);
            capture_log_reply(f, out, sizeof(out));
            assert(!strncmp(out, "[trust-bridge] op=8 result=5", 28));
            assert(out[strlen(out) - 1] == '\n');
        }
    }

    trust_bridge_free(f);
    puts("promoted client (unit): DER details parser + malformed/fuzz cases passed");
}

static void send_op76_local_ok(void) {
    mach_port_t r = receiver();
    struct trust_bridge_frame *f = trust_bridge_alloc();
    assert(f);
    xw_builder b;
    assert(!xw_builder_init(&b, f->bytes, TRUST_BRIDGE_MAX) && !xw_dict_begin(&b));
    assert(!xw_dict_add_uint64(&b, "operation", 0x76));
    assert(!xw_dict_end(&b));
    f->count = 0;
    f->ool = 0;
    f->cpx = b.len;
    f->total = b.len;
    f->msgid = TRUST_BRIDGE_CALL;
    /* Must NOT pass op-8 broker inspect, and must NOT log unsupported_op. */
    assert(!trust_bridge_inspect(f, 1));
    assert(!trust_bridge_unsupported_op(f));

    int pfd[2];
    assert(pipe(pfd) == 0);
    int saved = dup(STDERR_FILENO);
    assert(saved >= 0 && dup2(pfd[1], STDERR_FILENO) == STDERR_FILENO);
    close(pfd[1]);

    submit_native(f, (mach_msg_header_t){
        .msgh_remote_port = client_conn,
        .msgh_local_port = r,
        .msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE)
    });
    uint8_t m[MESSAGE_CAP] __attribute__((aligned(8)));
    mach_msg_header_t *h = (void *)m;
    receive(r, m, sizeof(m));

    assert(dup2(saved, STDERR_FILENO) == STDERR_FILENO);
    close(saved);
    char errlog[512];
    ssize_t nlog = read(pfd[0], errlog, sizeof(errlog) - 1);
    close(pfd[0]);
    if (nlog < 0) nlog = 0;
    errlog[nlog] = '\0';
    assert(!strstr(errlog, "unsupported operation=0x"));

    assert(h->msgh_id == XW_MSGH_ID_XPC_REPLY && !h->msgh_remote_port &&
           MACH_MSGH_BITS_LOCAL(h->msgh_bits) == 18);
    xw_envelope env;
    assert(!xw_envelope_parse(h, h->msgh_size, &env) && !env.ndescs && !env.body_is_ool);
    xw_reader rd;
    assert(!xw_reader_init(&rd, env.payload, env.payload_len, NULL, 0));
    xw_value v;
    assert(xw_dict_find(&rd, "error", &v) == XW_ERR_NOT_FOUND);
    assert(!xw_dict_find(&rd, "result", &v) && v.type == XW_TYPE_UINT64 && v.u64 == 0);
    assert(!xw_dict_find(&rd, "status", &v) && v.type == XW_TYPE_UINT64 && v.u64 == 0);

    mach_port_status_t st;
    uint32_t cnt = sizeof(st) / 4;
    assert(!ipc_port_get_attributes(0, r, MACH_PORT_RECEIVE_STATUS, &st, &cnt) &&
           !st.mps_sorights && !st.mps_msgcount);
    ipc_port_destroy(0, r);
    trust_bridge_free(f);
}

static void test_op76_unit(void) {
    /* 1. Direct trust_bridge_error() contract checks:
     *    - op=0x76 (no auditToken, count=0) -> {result: 0, status: 0}
     *    - op=0x76 with auditToken -> -4 error
     *    - op=0x77 (increment) -> -4 error + unsupported_op == 1
     *    - op=8 -> -4 error (never returns {result: 0})
     *    - zeroed frame -> -4 error */
    struct trust_bridge_frame *f = trust_bridge_alloc();
    assert(f);
    xw_builder b;
    xw_reader rd;
    xw_value v;

    /* Valid op=0x76 */
    assert(!xw_builder_init(&b, f->bytes, TRUST_BRIDGE_MAX) && !xw_dict_begin(&b));
    assert(!xw_dict_add_uint64(&b, "operation", 0x76) && !xw_dict_end(&b));
    f->msgid = TRUST_BRIDGE_CALL; f->ool = 0; f->count = 0; f->cpx = b.len; f->total = b.len;
    assert(!trust_bridge_inspect(f, 1));
    assert(!trust_bridge_unsupported_op(f));
    trust_bridge_error(f);
    assert(f->msgid == XW_MSGH_ID_XPC_REPLY && !f->ool && !f->count);
    assert(!xw_reader_init(&rd, f->bytes, f->cpx, NULL, 0));
    assert(xw_dict_find(&rd, "error", &v) == XW_ERR_NOT_FOUND);
    assert(!xw_dict_find(&rd, "result", &v) && v.type == XW_TYPE_UINT64 && v.u64 == 0);
    assert(!xw_dict_find(&rd, "status", &v) && v.type == XW_TYPE_UINT64 && v.u64 == 0);

    /* op=0x71 (SecTrustReportNetworkingAnalytics): local {status: true}. */
    assert(!xw_builder_init(&b, f->bytes, TRUST_BRIDGE_MAX) && !xw_dict_begin(&b));
    assert(!xw_dict_add_uint64(&b, "operation", 0x71));
    assert(!xw_dict_add_string(&b, "eventName", "com.apple.security.tls") &&
           !xw_dict_add_dict_begin(&b, "eventAttributes") && !xw_dict_end(&b) && !xw_dict_end(&b));
    f->msgid = TRUST_BRIDGE_CALL; f->ool = 0; f->count = 0; f->cpx = b.len; f->total = b.len;
    assert(!trust_bridge_inspect(f, 1));
    assert(!trust_bridge_unsupported_op(f));
    trust_bridge_error(f);
    assert(f->msgid == XW_MSGH_ID_XPC_REPLY && !f->ool && !f->count);
    assert(!xw_reader_init(&rd, f->bytes, f->cpx, NULL, 0));
    assert(xw_dict_find(&rd, "error", &v) == XW_ERR_NOT_FOUND);
    assert(!xw_dict_find(&rd, "status", &v) && v.type == XW_TYPE_BOOL && v.boolean);

    /* op=0x76 with auditToken must STILL return -4 error */
    static const uint8_t tok[32] = { 1 };
    assert(!xw_builder_init(&b, f->bytes, TRUST_BRIDGE_MAX) && !xw_dict_begin(&b));
    assert(!xw_dict_add_uint64(&b, "operation", 0x76));
    assert(!xw_dict_add_data(&b, "auditToken", tok, sizeof(tok)) && !xw_dict_end(&b));
    f->msgid = TRUST_BRIDGE_CALL; f->ool = 0; f->count = 0; f->cpx = b.len; f->total = b.len;
    assert(!trust_bridge_inspect(f, 1));
    assert(!trust_bridge_unsupported_op(f));
    trust_bridge_error(f);
    assert(!xw_reader_init(&rd, f->bytes, f->cpx, NULL, 0));
    assert(!xw_dict_find(&rd, "error", &v) && v.type == XW_TYPE_DICTIONARY);

    /* op=0x77 (increment) must remain rejected locally with -4 and log unsupported_op */
    assert(!xw_builder_init(&b, f->bytes, TRUST_BRIDGE_MAX) && !xw_dict_begin(&b));
    assert(!xw_dict_add_uint64(&b, "operation", 0x77) && !xw_dict_end(&b));
    f->msgid = TRUST_BRIDGE_CALL; f->ool = 0; f->count = 0; f->cpx = b.len; f->total = b.len;
    assert(!trust_bridge_inspect(f, 1));
    assert(trust_bridge_unsupported_op(f) == 1);
    trust_bridge_error(f);
    assert(!xw_reader_init(&rd, f->bytes, f->cpx, NULL, 0));
    assert(!xw_dict_find(&rd, "error", &v) && v.type == XW_TYPE_DICTIONARY);

    /* End-to-end IPC checks over live trust_bridge_worker (no broker contact) */
    send_op76_local_ok();
    send_local_reject(0x77, 0);
    send_local_reject(0x76, 1);

    trust_bridge_free(f);
    puts("promoted client (unit): op=0x76 local {result:0,status:0} + op=0x77/auditToken reject passed");
}

int main(int argc, char **argv) {
    const char *mode = argc > 1 ? argv[1] : "live";
    alarm(30);
    int listener = -1, dirfd = -1;
    pid_t broker = -1;
    char dir[] = "build/tb-XXXXXX";
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    if (!strcmp(mode, "concurrency") || !strcmp(mode, "unit")) {
        assert(mkdtemp(dir));
        dirfd = open(dir, O_RDONLY | O_DIRECTORY);
        assert(dirfd >= 0);
        snprintf(addr.sun_path, sizeof(addr.sun_path), "/proc/self/fd/%d/s", dirfd);
        listener = socket(AF_UNIX, SOCK_STREAM, 0);
        assert(listener >= 0 && !bind(listener, (void *)&addr, sizeof(addr)) && !listen(listener, 8));
        assert(!setenv("IOSWINE_TRUST_SOCK", addr.sun_path, 1));
        if (!strcmp(mode, "concurrency")) {
            broker = fork();
            assert(broker >= 0);
            if (!broker) { alarm(10); parallel_broker(listener); _exit(0); }
            close(listener);
            listener = -1;
        }
    }
    assert(!daemons_init());
    /* Idempotency check */
    assert(!daemons_init());
    if (!strcmp(mode, "unset") || !strcmp(mode, "relative")) {
        assert(!g_trust_service);
        assert(!bootstrap_lookup("com.apple.trustd"));
        printf("promoted client (%s): trustd inactive as expected\n", mode);
        return 0;
    }
    mach_port_t service = bootstrap_lookup("com.apple.trustd");
    assert(service && g_trust_service == service);
    mach_port_options_t opts = { .flags = 0x283f, .mpl = { 6 }, .service_port_name = service };
    assert(!ipc_port_construct(0, &opts, 0, &client_conn));
    struct {
        mach_msg_base_t b;
        mach_msg_port_descriptor_t a, e;
    } w = {
        .b = {
            { .msgh_bits = MACH_MSGH_BITS_COMPLEX | 19, .msgh_size = sizeof(w),
              .msgh_remote_port = service, .msgh_id = 0x77303074 },
            { 2 }
        },
        .a = { .name = client_conn, .disposition = 16 },
        .e = { .name = receiver(), .disposition = 20 }
    };
    assert(!ipc_msg(&w, MACH_SEND_MSG, sizeof(w), 0, 0, 0, 0, NULL, 0));

    if (!strcmp(mode, "unit")) {
        test_der_details_parser();
        test_op76_unit();
        /* Verify neither op=0x76 nor op=0x77 touched the broker listener socket. */
        int fl = fcntl(listener, F_GETFL, 0);
        assert(fl >= 0 && fcntl(listener, F_SETFL, fl | O_NONBLOCK) == 0);
        assert(accept(listener, NULL, NULL) < 0);
        close(listener);
        assert(!unlink(addr.sun_path) && !close(dirfd) && !rmdir(dir));
        puts("promoted client (unit): all DER + op=0x76 checks passed with 0 broker contacts");
        return 0;
    }
    if (!strcmp(mode, "concurrency")) {
        concurrent_enqueue();
        pthread_t clients[4];
        for (unsigned i = 0; i < 4; ++i)
            assert(!pthread_create(&clients[i], NULL, client_request, (void *)(uintptr_t)i));
        for (unsigned i = 0; i < 4; ++i) assert(!pthread_join(clients[i], NULL));
        int status;
        assert(waitpid(broker, &status, 0) == broker && WIFEXITED(status) && !WEXITSTATUS(status));
        assert(!unlink(addr.sun_path) && !close(dirfd) && !rmdir(dir));
        puts("promoted client: four simultaneous broker exchanges matched reverse-order replies");
        return 0;
    }
    if (!strcmp(mode, "dead")) {
        expect_error = 1;
        client_request(0);
        puts("promoted client (dead): unreachable socket produced local -4");
        return 0;
    }
    if (!strcmp(mode, "unsupported-op")) {
        send_local_reject(0x72, 0);
        send_local_reject(8, 1);
        client_request(0);
        puts("promoted client (unsupported-op): op 0x72 and auditToken rejected locally; op 8 succeeded");
        return 0;
    }
    client_request(0);
    pthread_t t[3];
    for (unsigned i = 0; i < 3; ++i)
        assert(!pthread_create(t + i, NULL, client_request, (void *)(uintptr_t)(i + 1)));
    for (unsigned i = 0; i < 3; ++i) assert(!pthread_join(t[i], NULL));
    puts("promoted client (live): four matching replies, send-once rights consumed");
    return 0;
}
