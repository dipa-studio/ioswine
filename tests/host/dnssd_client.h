/* Host client for a real DNS Mach listener; uses the named-listener harness. */
#pragma once
#include "dnssd.h"

static void submit_start(mach_port_name_t connection, mach_port_name_t ack) {
    message m;
    xw_builder b;
    assert(!xw_builder_init(&b, m.bytes + sizeof(m.h), sizeof(m) - sizeof(m.h)));
    assert(!xw_dict_begin(&b) && !xw_dict_add_string(&b, "command", "getaddrinfo"));
    assert(!xw_dict_add_uint64(&b, "id", 42) && !xw_dict_add_dict_begin(&b, "params"));
    assert(!xw_dict_add_string(&b, "hostname", "localhost") && !xw_dict_add_uint64(&b, "protocols", 1));
    assert(!xw_dict_end(&b) && !xw_dict_end(&b));
    m.h = (mach_msg_header_t){.msgh_bits =
                                  MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE),
                              .msgh_remote_port = connection,
                              .msgh_local_port = ack,
                              .msgh_id = XW_MSGH_ID_XPC,
                              .msgh_size = sizeof(m.h) + b.len};
    assert(!ipc_msg(&m, MACH_SEND_MSG, m.h.msgh_size, 0, 0, 0, 0, 0, 0));
}
static mach_port_name_t dnssd_client_handshake(mach_port_name_t destination, mach_port_name_t *endpoint) {
    mach_port_name_t connection;
    mach_port_options_t options = {.flags = 0x283f, .mpl = {6}, .service_port_name = destination};
    assert(!ipc_port_construct(ipc_task_self(), &options, 0, &connection));
    options.flags = 0x28ab;
    assert(!ipc_port_construct(ipc_task_self(), &options, 0, endpoint));
    /* 0x28ab does not insert a send right; MAKE_SEND transfers a real endpoint. */
    struct {
        mach_msg_base_t b;
        mach_msg_port_descriptor_t p[2];
    } w = {.b = {{.msgh_size = sizeof(w),
                  .msgh_id = DNSSD_WOOT,
                  .msgh_bits = MACH_MSGH_BITS_COMPLEX | MACH_MSG_TYPE_COPY_SEND,
                  .msgh_remote_port = destination},
                 {2}},
           .p = {{.disposition = MACH_MSG_TYPE_MOVE_RECEIVE, .name = connection},
                 {.disposition = MACH_MSG_TYPE_MAKE_SEND, .name = *endpoint}}};
    assert(!ipc_msg(&w, MACH_SEND_MSG, sizeof(w), 0, 0, 0, 0, 0, 0));
    return connection;
}
static void received(mach_port_name_t port, int result) {
    uint8_t data[2048];
    for (unsigned i = 0; !ipc_port_peek_size(port) && i < 2000; i++)
        usleep(1000);
    assert(ipc_port_peek_size(port));
    assert(!ipc_msg(data, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(data), port, 0, 0, 0, 0));
    mach_msg_header_t h;
    memcpy(&h, data, sizeof(h));
    assert(h.msgh_local_port == port);
    xw_reader rd;
    xw_value v, arr, item;
    assert(!xw_reader_init(&rd, data + sizeof(h), h.msgh_size - sizeof(h), 0, 0));
    if (!result) {
        assert(h.msgh_id == XW_MSGH_ID_XPC_REPLY && !xw_dict_find(&rd, "error", &v) && v.i64 == 0);
        return;
    }
    assert(h.msgh_id == XW_MSGH_ID_XPC && !xw_dict_find(&rd, "id", &v) && v.u64 == 42);
    assert(!xw_dict_find(&rd, "results", &arr) && !xw_array_at_v(&arr, 0, &item));
    assert(!xw_dict_find_v(&item, "rdata", &v) && v.len == 4 &&
           !memcmp(v.ptr, (uint8_t[]){127, 0, 0, 1}, 4));
}
