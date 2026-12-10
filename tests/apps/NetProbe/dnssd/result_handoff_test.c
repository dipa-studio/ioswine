/* Send a DNS-SD request both before and after w00t copyout through ordinary IPC. */
#define main named_listener_test_main
#include "launchd_listener_test.c"
#undef main

struct handshake {
    mach_msg_base_t base;
    mach_msg_port_descriptor_t connection, endpoint;
};

static mach_port_name_t begin_handshake(mach_port_name_t service) {
    mach_port_options_t options = {.flags = 0x283f, .mpl = {6}, .service_port_name = service};
    mach_port_name_t connection, endpoint;
    assert(!ipc_port_construct(ipc_task_self(), &options, 0, &connection));
    options.flags = 0x28ab;
    assert(!ipc_port_construct(ipc_task_self(), &options, 0, &endpoint));
    struct handshake woot = {
        .base = {{.msgh_bits = MACH_MSGH_BITS_COMPLEX | MACH_MSG_TYPE_COPY_SEND,
                  .msgh_remote_port = service, .msgh_size = sizeof(woot), .msgh_id = 0x77303074}, {2}},
        .connection = {.name = connection, .disposition = MACH_MSG_TYPE_MOVE_RECEIVE},
        .endpoint = {.name = endpoint, .disposition = MACH_MSG_TYPE_MAKE_SEND},
    };
    assert(!ipc_msg(&woot, MACH_SEND_MSG, sizeof(woot), 0, 0, 0, 0, NULL, 0));
    return connection;
}

static int send_start(mach_port_name_t connection, uint32_t msg_id) {
    message m = {0};
    xw_builder b;
    assert(!xw_builder_init(&b, m.bytes + sizeof(m.h), sizeof(m) - sizeof(m.h)));
    assert(!xw_dict_begin(&b) && !xw_dict_add_string(&b, "command", "getaddrinfo"));
    assert(!xw_dict_add_uint64(&b, "id", 1) && !xw_dict_end(&b));
    m.h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE);
    m.h.msgh_size = sizeof(m.h) + xw_builder_len(&b);
    m.h.msgh_remote_port = connection;
    m.h.msgh_local_port = reply;
    m.h.msgh_id = msg_id;
    return ipc_msg(&m, MACH_SEND_MSG, m.h.msgh_size, 0, 0, 0, 0, NULL, 0);
}

static void receive_id(message *m, mach_port_name_t receiver, uint32_t id) {
    assert(!ipc_msg(m, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(*m), receiver, 0, 0, NULL, 0));
    assert((uint32_t)m->h.msgh_id == id);
}

static void round_trip(mach_port_name_t listener, int early, uint32_t msg_id) {
    mach_port_name_t connection = begin_handshake(lookup(0));
    if (early) assert(!send_start(connection, msg_id));
    message m;
    receive_id(&m, listener, 0x77303074);
    struct handshake woot;
    memcpy(&woot, m.bytes, sizeof(woot));
    mach_port_name_t receiver = woot.connection.name;
    if (!early) assert(!send_start(connection, msg_id));
    receive_id(&m, receiver, msg_id);
    assert(m.h.msgh_local_port == receiver && m.h.msgh_remote_port);
    assert(MACH_MSGH_BITS_REMOTE(m.h.msgh_bits) == MACH_MSG_TYPE_PORT_SEND_ONCE);
    xw_reader r;
    xw_value v;
    assert(!xw_reader_init(&r, m.bytes + sizeof(m.h), m.h.msgh_size - sizeof(m.h), NULL, 0));
    assert(!xw_dict_find(&r, "command", &v) && v.type == XW_TYPE_STRING && !strcmp((const char *)v.ptr, "getaddrinfo"));
    assert(!xw_dict_find(&r, "id", &v) && v.type == XW_TYPE_UINT64 && v.u64 == 1);
    m.h.msgh_bits = MACH_MSG_TYPE_MOVE_SEND_ONCE;
    m.h.msgh_size = sizeof(m.h);
    m.h.msgh_local_port = MACH_PORT_NULL;
    m.h.msgh_id = 0x20000000;
    assert(!ipc_msg(&m, MACH_SEND_MSG, sizeof(m.h), 0, 0, 0, 0, NULL, 0));
    receive_id(&m, reply, 0x20000000);
    assert(ipc_port_peek_size(receiver) == 0 && ipc_port_peek_size(reply) == 0);
}

int main(int argc, char **argv) {
    reply = new_receiver();
    checkin(reply);
    mach_port_name_t listener = receive_reply(0, MACH_MSG_TYPE_PORT_RECEIVE);
    round_trip(listener, 0, XW_MSGH_ID_XPC);
    puts("PASS: request and reply after w00t copyout");
    if (argc == 2 && !strcmp(argv[1], "--baseline")) return 0;

    mach_port_name_t abandoned = begin_handshake(lookup(0));
    assert(!send_start(abandoned, XW_MSGH_ID_XPC));
    message m;
    assert(ipc_msg(&m, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(m.h), listener, 0, 0, NULL, 0) == MACH_RCV_TOO_LARGE);
    receive_id(&m, reply, MACH_NOTIFY_SEND_ONCE);
    assert(send_start(abandoned, XW_MSGH_ID_XPC) == MACH_SEND_INVALID_DEST);
    receive_id(&m, reply, MACH_NOTIFY_SEND_ONCE);
    round_trip(listener, 1, XW_MSGH_ID_XPC);
    round_trip(listener, 1, 0x40000000);
    puts("PASS: in-transit request delivered once with working send-once reply; discarded w00t cancels the request");
    return 0;
}
