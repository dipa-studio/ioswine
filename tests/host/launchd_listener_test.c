/* Named and anonymous listener transport, through the real launchd kobject, IPC queues and
 * xpcwire. No libxpc, Foundation, dispatch or keyboard service runs here. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "launchd.h"
#include "xpcwire.h"
/* The stale-reply test advances one epoch without destroying the queue, so
 * the normal receive path can actually encounter that deferred reply. */
#include "ipc.c"

/* Unrelated services must not intercept the connection handshake. */
#define UNEXPECTED_SERVICE(fn) int fn(const mach_msg_header_t *h, uint32_t n, \
        uint8_t *b, uint32_t cap, uint32_t *len) { \
    (void)h; (void)n; (void)b; (void)cap; (void)len; abort(); }
UNEXPECTED_SERVICE(bks_display_process_msg)
UNEXPECTED_SERVICE(iokit_process_msg)
UNEXPECTED_SERVICE(hidsys_process_msg)
UNEXPECTED_SERVICE(svchost_process_msg)
UNEXPECTED_SERVICE(notifyd_process_msg)
int hidsys_is_enabled(void) { return 0; }
void fakeboard_note_w00t(uint32_t service, uint32_t endpoint) {
    (void)service; (void)endpoint; abort();
}
int fakeboard_next_callout(uint8_t *b, uint32_t cap, uint32_t *n, uint32_t *id) {
    (void)b; (void)cap; (void)n; (void)id; return 0;
}
void snapshot_init(void) {}
void carender_init(void) {}
uint64_t _mach_absolute_time(void) { static uint64_t ticks; return ++ticks; }
int _mach_timebase_info(uint32_t *info) { info[0] = info[1] = 1; return 0; }
static unsigned vm_copies;
int _mach_vm_allocate(uint32_t task, uint64_t *addr, uint64_t n, int flags) {
    (void)task; (void)flags;
    *addr = (uintptr_t)malloc(n);
    if (!*addr) return KERN_RESOURCE_SHORTAGE;
    ++vm_copies;
    return KERN_SUCCESS;
}
int _mach_vm_deallocate(uint32_t task, uint64_t addr, uint64_t n) {
    (void)task; (void)n;
    assert(vm_copies);
    --vm_copies;
    free((void *)(uintptr_t)addr);
    return KERN_SUCCESS;
}

typedef union { uint8_t bytes[512]; mach_msg_header_t h; } message;
static mach_port_name_t reply;
static mach_port_name_t new_receiver(void) {
    mach_port_name_t name;
    assert(ipc_port_allocate(ipc_task_self(), MACH_PORT_RIGHT_RECEIVE, &name) == KERN_SUCCESS);
    return name;
}

static void request(uint32_t routine, const char *service, uint64_t type, uint64_t handle,
                    mach_port_name_t registered, mach_port_name_t dest_reply) {
    uint8_t dict[256];
    xw_builder b;
    assert(xw_builder_init(&b, dict, sizeof(dict)) == XW_OK);
    assert(xw_dict_begin(&b) == XW_OK);
    assert(xw_dict_add_uint64(&b, "type", type) == XW_OK);
    assert(xw_dict_add_uint64(&b, "handle", handle) == XW_OK);
    assert(xw_dict_add_string(&b, "name", service) == XW_OK);
    assert(xw_dict_add_uint64(&b, "flags", 0) == XW_OK);
    if (registered) assert(xw_dict_add_mach_send(&b, "port", registered, MACH_MSG_TYPE_COPY_SEND) == XW_OK);
    assert(xw_dict_end(&b) == XW_OK);

    message m;
    xw_envelope env = {0};
    uint32_t size;
    assert(xw_envelope_build_reply(&env, m.bytes, sizeof(m), dict, xw_builder_len(&b),
                                   b.descs, b.ndescs, &size) == XW_OK);
    m.h.msgh_bits = (m.h.msgh_bits & MACH_MSGH_BITS_COMPLEX) |
                    MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, dest_reply ? MACH_MSG_TYPE_MAKE_SEND_ONCE : 0);
    m.h.msgh_remote_port = 0x203; /* bootstrap_port */
    m.h.msgh_local_port = dest_reply;
    m.h.msgh_id = XW_MSGH_ID_XPC | routine;
    assert(ipc_msg(&m, MACH_SEND_MSG, size, 0, 0, 0, 0, NULL, 0) == MACH_MSG_SUCCESS);
}

static mach_port_name_t receive_reply(int64_t expected_error, unsigned disposition) {
    message m;
    xw_envelope env;
    xw_reader r;
    xw_value v;
    int64_t error;
    assert(ipc_msg(&m, MACH_RCV_MSG | MACH_RCV_TIMEOUT | (3u << 24), 0, sizeof(m), reply, 0, 0, NULL, 0) == MACH_MSG_SUCCESS);
    assert(xw_envelope_parse(&m, m.h.msgh_size, &env) == XW_OK);
    assert(env.id == XW_MSGH_ID_XPC_REPLY && env.local == reply);
    uint32_t *trailer = (uint32_t *)(m.bytes + env.size);
    assert(trailer[1] == 52 && trailer[6] == 0 && trailer[10] == 1);
    assert(xw_reader_init(&r, env.payload, env.payload_len, env.descs, env.ndescs) == XW_OK);
    assert(xw_dict_find(&r, "error", &v) == XW_OK && xw_as_int64(&v, &error) == XW_OK);
    assert(error == expected_error);
    if (!disposition) {
        assert(!env.ndescs && !(env.bits & MACH_MSGH_BITS_COMPLEX));
        assert(xw_dict_find(&r, "port", &v) == XW_ERR_NOT_FOUND);
        return MACH_PORT_NULL;
    }
    assert(env.ndescs == 1 && env.descs[0].disposition == disposition);
    assert(xw_dict_find(&r, "port", &v) == XW_OK && v.desc == 0);
    if (disposition == MACH_MSG_TYPE_PORT_RECEIVE) {
        assert(v.type == XW_TYPE_MACH_RECV);
    } else {
        assert(v.type == XW_TYPE_MACH_SEND);
        assert(xw_dict_find(&r, "req_pid", &v) == XW_OK && v.u64 == (uint64_t)getpid());
        assert(xw_dict_find(&r, "rec_execcnt", &v) == XW_OK && v.u64 == 1);
    }
    return (mach_port_name_t)env.descs[0].obj;
}

static void checkin(mach_port_name_t dest_reply) {
    request(LAUNCHD_ROUTINE_XPC_CHECKIN, LAUNCHD_TEST_LISTENER, 6, 0, 0, dest_reply);
}
static mach_port_name_t lookup(int expected_error) {
    request(LAUNCHD_ROUTINE_XPC_LOOKUP, LAUNCHD_TEST_LISTENER, 6, 0, 0, reply);
    return receive_reply(expected_error, expected_error ? 0 : MACH_MSG_TYPE_PORT_SEND);
}
static void test_scope(void) {
    const char *ordinary = "org.ioswine.test.registered";
    mach_port_name_t port = new_receiver();
    assert(ipc_port_insert_right(0, port, port, MACH_MSG_TYPE_MAKE_SEND) == KERN_SUCCESS);
    request(LAUNCHD_ROUTINE_REGISTER, ordinary, 7, 0, port, reply);
    receive_reply(0, 0);
    request(LAUNCHD_ROUTINE_XPC_LOOKUP, ordinary, 6, 0, 0, reply);
    assert(receive_reply(0, MACH_MSG_TYPE_PORT_SEND) == port);
    request(LAUNCHD_ROUTINE_XPC_CHECKIN, ordinary, 6, 0, 0, reply);
    receive_reply(124, 0);
    request(LAUNCHD_ROUTINE_XPC_CHECKIN, "com.apple.UIKit.KeyboardManagement.hosted", 6, 0, 0, reply);
    receive_reply(124, 0);
    request(LAUNCHD_ROUTINE_REGISTER, LAUNCHD_TEST_LISTENER, 7, 0, port, reply);
    receive_reply(16, 0);
    request(LAUNCHD_ROUTINE_CHECKIN, LAUNCHD_TEST_LISTENER, 7, 0, 0, reply);
    receive_reply(124, 0);
    request(LAUNCHD_ROUTINE_XPC_CHECKIN, LAUNCHD_TEST_LISTENER, 7, 0, 0, reply);
    receive_reply(124, 0);
    request(LAUNCHD_ROUTINE_XPC_CHECKIN, LAUNCHD_TEST_LISTENER, 6, 1, 0, reply);
    receive_reply(124, 0);
    request(LAUNCHD_ROUTINE_XPC_CHECKIN, LAUNCHD_TEST_LISTENER, 6, 0, port, reply);
    receive_reply(124, 0);
    /* libxpc's attribute copy and per-pid domain bootstrap. */
    request(LAUNCHD_ROUTINE_COPY_ATTRS, ordinary, 6, 0, 0, reply);
    receive_reply(LAUNCHD_ERR_NO_SUCH_SERVICE, 0);
    request(LAUNCHD_ROUTINE_PID_DOMAIN_INIT, "", 6, 0, 0, reply);
    receive_reply(0, 0);
    request(LAUNCHD_ROUTINE_PID_DOMAIN_UNCORK, "", 6, 0, 0, reply);
    receive_reply(0, 0);
    request(0x2ff, ordinary, 6, 0, 0, reply);
    receive_reply(124, 0);
}

static void test_dropped_reply(void) {
    mach_port_name_t abandoned = new_receiver();
    checkin(MACH_PORT_NULL);
    checkin(abandoned);
    checkin(reply);
    receive_reply(16, 0);
    lookup(124);
    assert(ipc_port_destroy(0, abandoned) == KERN_SUCCESS);
    abandoned = new_receiver();
    checkin(abandoned);
    message m;
    assert(ipc_msg(&m, MACH_RCV_MSG | MACH_RCV_TIMEOUT | MACH_RCV_LARGE, 0, sizeof(m.h), abandoned, 0, 0, NULL, 0) == MACH_RCV_TOO_LARGE);
    checkin(reply);
    receive_reply(16, 0);
    assert(ipc_msg(&m, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(m.h), abandoned, 0, 0, NULL, 0) == MACH_RCV_TOO_LARGE);
    assert(ipc_port_destroy(0, abandoned) == KERN_SUCCESS);
}

static uint32_t send_rights(mach_port_name_t listener) {
    mach_port_status_t status;
    uint32_t count = sizeof(status) / sizeof(uint32_t);
    assert(ipc_port_get_attributes(0, listener, MACH_PORT_RECEIVE_STATUS, &status, &count) == KERN_SUCCESS);
    return status.mps_srights;
}

static void test_stale_checkin(int supersede) {
    mach_port_name_t old = new_receiver();
    checkin(old);
    ipc_lock();
    ipc_port_from_name(old)->gen++;
    ipc_unlock();
    if (supersede) checkin(reply);
    message m = {0};
    assert(ipc_msg(&m, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(m), old, 0, 0, NULL, 0) == MACH_RCV_BODY_ERROR);
    if (supersede) {
        mach_port_name_t live = receive_reply(0, MACH_MSG_TYPE_PORT_RECEIVE);
        assert(live && ipc_port_destroy(0, live) == KERN_SUCCESS);
    }
    lookup(124);
    assert(ipc_port_destroy(0, old) == KERN_SUCCESS);
}

static void test_reused_listener_slot(void) {
    mach_port_name_t relay = new_receiver();
    checkin(reply);
    mach_port_name_t old = receive_reply(0, MACH_MSG_TYPE_PORT_RECEIVE);
    struct ipc_port *slot = ipc_port_from_name(old);
    assert(slot && ipc_port_destroy(0, old) == KERN_SUCCESS);
    mach_port_name_t unrelated = new_receiver();
    assert(ipc_port_from_name(unrelated) == slot);

    /* The unrelated receive right has no name while queued. A new check-in
     * must not reclaim its slot, even though it used to hold the listener. */
    struct { mach_msg_base_t base; mach_msg_port_descriptor_t port; } transfer = {
        .base = {{.msgh_bits = MACH_MSGH_BITS_COMPLEX | MACH_MSG_TYPE_MAKE_SEND,
                  .msgh_size = sizeof(transfer), .msgh_remote_port = relay}, {1}},
        .port = {.name = unrelated, .disposition = MACH_MSG_TYPE_MOVE_RECEIVE},
    };
    assert(ipc_msg(&transfer, MACH_SEND_MSG, sizeof(transfer), 0, 0, 0, 0, NULL, 0) == MACH_MSG_SUCCESS);
    checkin(reply);
    mach_port_name_t live = receive_reply(0, MACH_MSG_TYPE_PORT_RECEIVE);
    assert(live && ipc_port_from_name(live) != slot);
    message m;
    assert(ipc_msg(&m, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(m), relay, 0, 0, NULL, 0) == MACH_MSG_SUCCESS);
    memcpy(&transfer, m.bytes, sizeof(transfer));
    assert(transfer.port.name && ipc_port_from_name(transfer.port.name) == slot);
    assert(ipc_port_destroy(0, live) == KERN_SUCCESS);
}

static void deliver_id(mach_port_name_t sender, mach_port_name_t receiver, uint32_t id) {
    message m = {.h = {.msgh_bits = MACH_MSG_TYPE_COPY_SEND, .msgh_size = sizeof(m.h),
                       .msgh_remote_port = sender, .msgh_id = id}};
    assert(ipc_msg(&m, MACH_SEND_MSG, m.h.msgh_size, 0, 0, 0, 0, NULL, 0) == MACH_MSG_SUCCESS);
    assert(ipc_msg(&m, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(m), receiver, 0, 0, NULL, 0) == MACH_MSG_SUCCESS);
    assert(m.h.msgh_id == id && m.h.msgh_local_port == receiver);
}

static mach_port_name_t test_handshake(mach_port_name_t listener, mach_port_name_t peer) {
    mach_port_name_t connection, endpoint, unrelated = new_receiver();
    mach_port_options_t options = {.flags = 0x283f, .mpl = {6}, .service_port_name = peer};
    assert(ipc_port_construct(ipc_task_self(), &options, 0, &connection) == KERN_SUCCESS);
    options.flags = 0x28ab;
    assert(ipc_port_construct(ipc_task_self(), &options, 0, &endpoint) == KERN_SUCCESS);
    struct {
        mach_msg_base_t base;
        mach_msg_port_descriptor_t connection, endpoint;
    } woot = {
        .base = {{.msgh_bits = MACH_MSGH_BITS_COMPLEX | MACH_MSG_TYPE_COPY_SEND,
                  .msgh_size = sizeof(woot), .msgh_remote_port = peer, .msgh_id = 0x77303074}, {2}},
        .connection = {.name = connection, .disposition = MACH_MSG_TYPE_MOVE_RECEIVE},
        .endpoint = {.name = endpoint, .disposition = MACH_MSG_TYPE_MAKE_SEND},
    };
    assert(ipc_msg(&woot, MACH_SEND_MSG, sizeof(woot), 0, 0, 0, 0, NULL, 0) == MACH_MSG_SUCCESS);
    mach_msg_header_t early = {.msgh_bits = MACH_MSG_TYPE_COPY_SEND, .msgh_size = sizeof(early),
                               .msgh_remote_port = connection, .msgh_id = XW_MSGH_ID_XPC};
    assert(!ipc_msg(&early, MACH_SEND_MSG, sizeof(early), 0, 0, 0, 0, NULL, 0));
    message m;
    assert(ipc_msg(&m, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(m), listener, 0, 0, NULL, 0) == MACH_MSG_SUCCESS);
    memcpy(&woot, m.bytes, sizeof(woot));
    assert(woot.base.header.msgh_id == 0x77303074 && woot.base.header.msgh_local_port == listener);
    assert(woot.base.body.msgh_descriptor_count == 2);
    int type;
    assert(woot.connection.disposition == MACH_MSG_TYPE_PORT_RECEIVE);
    assert(!ipc_msg(&m, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(m), woot.connection.name, 0, 0, NULL, 0));
    assert(m.h.msgh_id == early.msgh_id && m.h.msgh_local_port == woot.connection.name);
    assert(ipc_port_type(0, woot.connection.name, &type) == KERN_SUCCESS && type == MACH_PORT_TYPE_RECEIVE);
    assert(woot.endpoint.disposition == MACH_MSG_TYPE_PORT_SEND && woot.endpoint.name == endpoint);
    assert(ipc_port_type(0, connection, &type) == KERN_SUCCESS && type == MACH_PORT_TYPE_SEND);
    uint64_t policy = UINT64_MAX;
    assert(ipc_port_is_connection_for_service(ipc_task_self(), woot.connection.name, listener, &policy) == KERN_SUCCESS);
    assert(policy == 0);
    assert(ipc_port_is_connection_for_service(ipc_task_self(), unrelated, listener, &policy) != KERN_SUCCESS);
    assert(ipc_port_is_connection_for_service(ipc_task_self(), connection, listener, &policy) != KERN_SUCCESS);
    assert(ipc_port_is_connection_for_service(ipc_task_self(), woot.connection.name, unrelated, &policy) != KERN_SUCCESS);
    options.service_port_name = unrelated;
    mach_port_name_t unbound;
    assert(ipc_port_construct(ipc_task_self(), &options, 0, &unbound) == KERN_SUCCESS);
    assert(ipc_port_is_connection_for_service(ipc_task_self(), unbound, listener, &policy) != KERN_SUCCESS);
    deliver_id(connection, woot.connection.name, 101);
    deliver_id(woot.endpoint.name, endpoint, 102);
    return woot.connection.name;
}

/* An NSXPCListenerEndpoint carries a Mach send right as an attachment. It is
 * neither the bootstrap service nor the receiving end of the w00t connection. */
struct anonymous_handshake {
    mach_msg_base_t base;
    mach_msg_port_descriptor_t connection, endpoint;
};

static int send_message(void *msg) {
    return ipc_msg(msg, MACH_SEND_MSG, ((mach_msg_header_t *)msg)->msgh_size, 0, 0, 0, 0, NULL, 0);
}

static void check_received(const message *m, mach_port_t member, uint32_t id, int kernel) {
    assert(m->h.msgh_id == id && m->h.msgh_local_port == member);
    const uint32_t *trailer = (const void *)(m->bytes + ((m->h.msgh_size + 3u) & ~3u));
    assert(trailer[1] == 52);
    if (kernel) {
        assert(m->h.msgh_bits == MACH_MSGH_BITS(0, MACH_MSG_TYPE_PORT_SEND_ONCE));
        assert(m->h.msgh_remote_port == MACH_PORT_NULL && trailer[3] == 0 && trailer[4] == 1);
        for (unsigned i = 5; i <= 12; ++i) assert(!trailer[i]);
    } else assert(trailer[6] == 501 && trailer[10] == (uint32_t)getpid() && trailer[12] == 1);
}

static void receive_message(message *m, mach_port_t name, uint32_t id, int kernel) {
    assert(!ipc_msg(m, MACH_RCV_MSG | MACH_RCV_TIMEOUT | (3u << 24), 0, sizeof(*m), name, 0, 0, NULL, 0));
    check_received(m, name, id, kernel);
}

static mach_port_t pass_anonymous_endpoint(mach_port_t listener, mach_port_t relay) {
    const uint32_t endpoint[] = {XW_MAGIC_CPX, XW_VERSION, XW_TYPE_ENDPOINT};
    xw_desc attachment = {.dtype = XW_DESC_PORT, .obj = listener, .disposition = MACH_MSG_TYPE_MOVE_SEND};
    message m;
    uint32_t size;
    mach_port_t send;
    int acquired;
    assert(!ipc_port_extract_right(0, listener, MACH_MSG_TYPE_MAKE_SEND, &send, &acquired));
    assert(send == listener && acquired == MACH_MSG_TYPE_PORT_SEND);
    assert(!xw_envelope_build_reply(&(xw_envelope){.local = relay}, m.bytes, sizeof(m),
                                    (const uint8_t *)endpoint, sizeof(endpoint), &attachment, 1, &size));
    m.h.msgh_bits = MACH_MSGH_BITS_COMPLEX | MACH_MSG_TYPE_MAKE_SEND;
    m.h.msgh_id = XW_MSGH_ID_XPC;
    assert(!send_message(&m));
    int type;
    assert(!ipc_port_type(0, listener, &type) && type == MACH_PORT_TYPE_RECEIVE);
    receive_message(&m, relay, XW_MSGH_ID_XPC, 0);
    xw_envelope env;
    xw_reader r;
    xw_value value;
    uint32_t index;
    assert(!xw_envelope_parse(&m, m.h.msgh_size, &env) && env.ndescs == 1);
    assert(!xw_reader_init(&r, env.payload, env.payload_len, env.descs, env.ndescs));
    assert(!xw_reader_root(&r, &value) && !xw_as_endpoint(&value, &index) && index == 0);
    assert(env.descs[index].disposition == MACH_MSG_TYPE_PORT_SEND);
    return (mach_port_t)env.descs[index].obj;
}

static struct anonymous_handshake send_handshake(mach_port_t service) {
    mach_port_options_t options = {.flags = 0x203f, .mpl = {6}};
    struct anonymous_handshake w = {
        .base = {{.msgh_bits = MACH_MSGH_BITS_COMPLEX | MACH_MSG_TYPE_COPY_SEND,
                  .msgh_size = sizeof(w), .msgh_remote_port = service, .msgh_id = 0x77303074}, {2}},
        .connection = {.disposition = MACH_MSG_TYPE_MOVE_RECEIVE},
        .endpoint = {.disposition = MACH_MSG_TYPE_MAKE_SEND},
    };
    assert(!ipc_port_construct(0, &options, 0, &w.connection.name));
    options.flags = 0x20ab;
    assert(!ipc_port_construct(0, &options, 0, &w.endpoint.name));
    assert(!send_message(&w));
    return w;
}

static int send_word(mach_port_t dest, unsigned dest_disp, mach_port_t ack, uint32_t id, uint32_t word) {
    struct { mach_msg_header_t h; uint32_t word; } m = {
        .h = {.msgh_bits = MACH_MSGH_BITS(dest_disp, ack ? MACH_MSG_TYPE_MAKE_SEND_ONCE : 0),
              .msgh_size = sizeof(m), .msgh_remote_port = dest, .msgh_local_port = ack, .msgh_id = id},
        .word = word,
    };
    return send_message(&m);
}

static uint32_t received_word(message *m) {
    uint32_t word;
    memcpy(&word, m->bytes + sizeof(m->h), sizeof(word));
    return word;
}

static mach_port_t ready_receiver;
static void record_word_ready(mach_port_name_t name, uint32_t size) {
    if (size == sizeof(mach_msg_header_t) + sizeof(uint32_t)) ready_receiver = name;
}

static void test_anonymous_endpoint(void) {
    mach_port_t listener = new_receiver(), relay = new_receiver(), ack = new_receiver(), notify = new_receiver(), previous;
    assert(!ipc_port_request_notification(0, listener, MACH_NOTIFY_NO_SENDERS, 1, notify,
                                          MACH_MSG_TYPE_MAKE_SEND_ONCE, &previous));
    /* No previous make-send: arming sync=1 must not cancel this listener. */
    assert(!previous && !ipc_port_peek_size(notify));
    mach_port_t send = pass_anonymous_endpoint(listener, relay);
    struct anonymous_handshake clients[2];
    for (unsigned i = 0; i < 2; ++i) clients[i] = send_handshake(send);
    assert(!ipc_port_deallocate(0, send)); /* both queued w00ts still hold destination rights */
    uint32_t nonce = (uint32_t)getpid();
    ready_receiver = MACH_PORT_NULL;
    ipc_set_enqueue_hook(record_word_ready);
    for (unsigned i = 0; i < 2; ++i) {
        mach_port_t c = clients[i].connection.name;
        assert(!send_word(c, MACH_MSG_TYPE_COPY_SEND, ack, XW_MSGH_ID_XPC, nonce + 10*i));
        assert(!send_word(c, MACH_MSG_TYPE_COPY_SEND, ack, XW_MSGH_ID_XPC, nonce + 10*i + 1));
        assert(!ipc_port_has_receive_right(c) && !ipc_port_peek_size(c));
    }
    assert(!ready_receiver); /* no knote on the sender alias */
    message m;
    for (unsigned i = 0; i < 2; ++i) {
        assert(!ipc_port_peek_size(notify));
        ready_receiver = MACH_PORT_NULL;
        ipc_set_enqueue_hook(record_word_ready);
        receive_message(&m, listener, 0x77303074, 0);
        ipc_set_enqueue_hook(NULL);
        struct anonymous_handshake w;
        memcpy(&w, m.bytes, sizeof(w));
        mach_port_t c = clients[i].connection.name;
        assert(w.connection.disposition == MACH_MSG_TYPE_PORT_RECEIVE && w.endpoint.name == clients[i].endpoint.name);
        assert(ready_receiver == w.connection.name && ipc_port_peek_size(ready_receiver) == sizeof(m.h) + sizeof(uint32_t));
        assert(!send_word(c, MACH_MSG_TYPE_COPY_SEND, ack, XW_MSGH_ID_XPC, nonce + 10*i + 2));
        /* Dropping only the sender name must not destroy the transferred receive right or its FIFO. */
        assert(!ipc_port_destroy(0, c));
        for (unsigned j = 0; j < 3; ++j) {
            receive_message(&m, w.connection.name, XW_MSGH_ID_XPC, 0);
            assert(received_word(&m) == nonce + 10*i + j);
            assert(m.h.msgh_bits == MACH_MSGH_BITS(MACH_MSG_TYPE_PORT_SEND_ONCE, MACH_MSG_TYPE_PORT_SEND));
            mach_port_t once = m.h.msgh_remote_port;
            assert(!send_word(once, MACH_MSG_TYPE_MOVE_SEND_ONCE, 0, XW_MSGH_ID_XPC_REPLY, received_word(&m)));
            receive_message(&m, ack, XW_MSGH_ID_XPC_REPLY, 0);
            assert(received_word(&m) == nonce + 10*i + j);
            assert(m.h.msgh_bits == MACH_MSGH_BITS(0, MACH_MSG_TYPE_PORT_SEND_ONCE));
            assert(send_word(once, MACH_MSG_TYPE_MOVE_SEND_ONCE, 0, XW_MSGH_ID_XPC_REPLY, 0) == MACH_SEND_INVALID_DEST);
        }
        /* An application message with a notification ID retains its real sender. */
        assert(!send_word(w.endpoint.name, MACH_MSG_TYPE_COPY_SEND, 0, MACH_NOTIFY_NO_SENDERS, nonce));
        receive_message(&m, clients[i].endpoint.name, MACH_NOTIFY_NO_SENDERS, 0);
        assert(m.h.msgh_bits == MACH_MSGH_BITS(0, MACH_MSG_TYPE_PORT_SEND));
        assert(!ipc_port_destroy(0, w.connection.name) && !ipc_port_destroy(0, w.endpoint.name));
    }
    receive_message(&m, notify, MACH_NOTIFY_NO_SENDERS, 1);
    assert(((mach_no_senders_notification_t *)m.bytes)->not_count == 1);
    assert(!ipc_port_peek_size(listener) && !ipc_port_peek_size(ack));
    assert(!ipc_port_destroy(0, listener) && !ipc_port_destroy(0, relay) && !ipc_port_destroy(0, ack));
    assert(!ipc_port_destroy(0, notify));
}

/* Throw away a w00t before copyout. It owns the connection's receive right;
 * the connection's queued request owns a reply. Both must die exactly once. */
static void test_abandoned_handshake(void) {
    mach_port_t listener = new_receiver(), ack = new_receiver(), death = new_receiver(), set, previous;
    assert(!ipc_port_insert_right(0, listener, listener, MACH_MSG_TYPE_MAKE_SEND));
    assert(!ipc_port_allocate(0, MACH_PORT_RIGHT_PORT_SET, &set));
    assert(!ipc_port_insert_member(0, ack, set));
    struct anonymous_handshake w = send_handshake(listener);
    mach_port_t connection = w.connection.name;
    assert(!ipc_port_request_notification(0, connection, MACH_NOTIFY_DEAD_NAME, 0, death,
                                          MACH_MSG_TYPE_MAKE_SEND_ONCE, &previous) && !previous);
    assert(!send_word(connection, MACH_MSG_TYPE_COPY_SEND, ack, XW_MSGH_ID_XPC, 7));
    struct ipc_port *old_slot = ipc_port_from_name(connection);
    message m;
    assert(ipc_msg(&m, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(m.h), listener, 0, 0, NULL, 0) == MACH_RCV_TOO_LARGE);
    assert(!ipc_msg(&m, MACH_RCV_MSG | MACH_RCV_TIMEOUT | (3u << 24), 0, sizeof(m), set, 0, 0, NULL, 0));
    check_received(&m, ack, MACH_NOTIFY_SEND_ONCE, 1); /* actual member, never set or NULL */
    receive_message(&m, death, MACH_NOTIFY_DEAD_NAME, 1);
    assert(((mach_dead_name_notification_t *)m.bytes)->not_port == connection);
    uint32_t refs;
    assert(!ipc_port_get_refs(0, connection, MACH_PORT_RIGHT_DEAD_NAME, &refs) && refs == 2);
    mach_port_t replacement = new_receiver();
    assert(ipc_port_from_name(replacement) == old_slot);
    assert(send_word(connection, MACH_MSG_TYPE_COPY_SEND, 0, XW_MSGH_ID_XPC, 8) == MACH_SEND_INVALID_DEST);
    assert(!ipc_port_peek_size(replacement) && !ipc_port_peek_size(ack) && !ipc_port_peek_size(death));
    assert(!ipc_port_destroy(0, connection) && !ipc_port_destroy(0, w.endpoint.name));
    assert(!ipc_port_destroy(0, replacement) && !ipc_port_destroy(0, set));
    assert(!ipc_port_destroy(0, listener) && !ipc_port_destroy(0, ack) && !ipc_port_destroy(0, death));
}

static void test_nested_transfer(int circular) {
    mach_port_t a = new_receiver(), b = new_receiver();
    assert(!ipc_port_insert_right(0, a, a, MACH_MSG_TYPE_MAKE_SEND));
    assert(!ipc_port_insert_right(0, b, b, MACH_MSG_TYPE_MAKE_SEND));
    struct anonymous_handshake duplicate = {
        .base = {{.msgh_bits = MACH_MSGH_BITS_COMPLEX | MACH_MSG_TYPE_COPY_SEND,
                  .msgh_remote_port = b, .msgh_size = sizeof(duplicate)}, {2}},
        .connection = {.name = a, .disposition = MACH_MSG_TYPE_MOVE_RECEIVE},
        .endpoint = {.name = a, .disposition = MACH_MSG_TYPE_MOVE_RECEIVE},
    };
    assert(send_message(&duplicate) == MACH_SEND_INVALID_RIGHT);
    assert(ipc_port_has_receive_right(a) && !ipc_port_peek_size(b));

    uint32_t data = 714;
    struct { mach_msg_base_t base; mach_msg_port_descriptor_t receive; mach_msg_ool_descriptor_t ool; } transfer = {
        .base = {{.msgh_bits = MACH_MSGH_BITS_COMPLEX | MACH_MSG_TYPE_COPY_SEND,
                  .msgh_remote_port = b, .msgh_size = sizeof(transfer)}, {2}},
        .receive = {.name = a, .disposition = MACH_MSG_TYPE_MOVE_RECEIVE},
        .ool = {.address = (uintptr_t)&data, .type = MACH_MSG_OOL_DESCRIPTOR, .size = sizeof(data)},
    };
    assert(!send_message(&transfer) && vm_copies == 1);
    data = 715;
    if (circular) {
        /* Putting B into A while A is inside B makes both queues unreachable. */
        transfer.base.header.msgh_remote_port = a;
        transfer.receive.name = b;
        assert(!send_message(&transfer));
    } else {
        message m;
        receive_message(&m, b, 0, 0);
        memcpy(&transfer, m.bytes, sizeof(transfer));
        assert(transfer.ool.deallocate && *(uint32_t *)(uintptr_t)transfer.ool.address == 714);
        ipc_msg_destroy(&m);
    }
    assert(!vm_copies);
    int type;
    assert(!ipc_port_type(0, a, &type) && type == MACH_PORT_TYPE_DEAD_NAME);
    assert(ipc_port_has_receive_right(b) == !circular);
    assert(!ipc_port_destroy(0, a) && !ipc_port_destroy(0, b));
}

int main(void) {
    reply = new_receiver();
    const char *pasted = "com.apple.pasteboard.pasted";
    if (strcmp(LAUNCHD_TEST_LISTENER, pasted)) {
        request(LAUNCHD_ROUTINE_XPC_CHECKIN, pasted, 6, 0, 0, reply);
        receive_reply(124, 0);
        assert(ioswine_declare_pasted() && !ioswine_declare_pasted());
        request(LAUNCHD_ROUTINE_XPC_LOOKUP, pasted, 6, 0, 0, reply);
        receive_reply(124, 0); /* Declaration alone is not a running service. */
        request(LAUNCHD_ROUTINE_XPC_CHECKIN, pasted, 6, 0, 0, reply);
        mach_port_name_t receive = receive_reply(0, MACH_MSG_TYPE_PORT_RECEIVE);
        request(LAUNCHD_ROUTINE_XPC_LOOKUP, pasted, 6, 0, 0, reply);
        assert(receive_reply(0, MACH_MSG_TYPE_PORT_SEND) == receive);
        assert(!ipc_port_destroy(0, receive));
        puts("pasted: ordinary kernel denied check-in before activation; Foundation-style check-in then lookup passed");
    }
    test_scope();
    test_anonymous_endpoint();
    test_abandoned_handshake();
    test_nested_transfer(0);
    test_nested_transfer(1);
    test_dropped_reply();
    test_stale_checkin(0);
    test_stale_checkin(1);
    test_reused_listener_slot();
    lookup(124);
    checkin(reply);
    mach_port_name_t listener = receive_reply(0, MACH_MSG_TYPE_PORT_RECEIVE);
    int type;
    assert(ipc_port_type(0, listener, &type) == KERN_SUCCESS && type == MACH_PORT_TYPE_RECEIVE);
    checkin(reply);
    receive_reply(16, 0);
    mach_port_name_t peer = lookup(0);
    assert(lookup(0) == peer);
    assert(send_rights(listener) == 1);
    mach_port_name_t previous_connection = test_handshake(listener, peer);
    assert(ipc_port_deallocate(0, peer) == KERN_SUCCESS);
    assert(ipc_port_deallocate(0, peer) == KERN_SUCCESS);
    assert(ipc_port_type(0, listener, &type) == KERN_SUCCESS && type == MACH_PORT_TYPE_RECEIVE);
    request(LAUNCHD_ROUTINE_XPC_LOOKUP, LAUNCHD_TEST_LISTENER, 6, 0, 0, reply);
    assert(send_rights(listener) == 0);
    assert(ipc_port_destroy(0, listener) == KERN_SUCCESS);
    /* A queued lookup cannot resurrect the dead endpoint. */
    assert(receive_reply(0, MACH_MSG_TYPE_PORT_SEND) == MACH_PORT_NULL);
    lookup(124);
    checkin(reply);
    mach_port_name_t next = receive_reply(0, MACH_MSG_TYPE_PORT_RECEIVE);
    assert(next != MACH_PORT_NULL && next != listener);
    uint64_t policy;
    assert(ipc_port_is_connection_for_service(ipc_task_self(), previous_connection, next, &policy) != KERN_SUCCESS);
    /* A dynamic send-only registration cannot name a later incarnation. */
    const char *alias = "org.ioswine.test.previous-listener";
    request(LAUNCHD_ROUTINE_REGISTER, alias, 7, 0, lookup(0), reply);
    receive_reply(0, 0);
    assert(ipc_port_destroy(0, next) == KERN_SUCCESS);
    checkin(reply);
    assert(receive_reply(0, MACH_MSG_TYPE_PORT_RECEIVE) != MACH_PORT_NULL);
    request(LAUNCHD_ROUTINE_XPC_LOOKUP, alias, 6, 0, 0, reply);
    receive_reply(124, 0);
    puts("launchd_listener_test: named and anonymous w00t, FIFO, right lifetime and notification headers passed");
    return 0;
}
