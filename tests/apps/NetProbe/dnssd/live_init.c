#include "dnssd.h"
#include "launchd.h"
#include "svchost.h"

/* Private-build glue. Get the named listener's actual receive right using
 * the same 0x325 check-in as libxpc. Never turn it into a sync svchost alias. */
int dnssd_live_init(void) {
    int kr = svchost_init();
    const char *on = lsk_getenv("IOSWINE_DNSSD_LIVE");
    if (kr || !on || on[0] != '1' || on[1])
        return kr;
    uint32_t reply = ipc_mach_reply_port();
    if (!reply)
        return KERN_RESOURCE_SHORTAGE;
    union {
        mach_msg_header_t h;
        uint8_t bytes[512];
    } m;
    xw_builder b;
    xw_builder_init(&b, m.bytes + sizeof(m.h), sizeof(m) - sizeof(m.h));
    xw_dict_begin(&b);
    xw_dict_add_string(&b, "name", "com.apple.dnssd.service");
    xw_dict_add_uint64(&b, "type", 6);
    xw_dict_add_uint64(&b, "handle", 0);
    xw_dict_add_uint64(&b, "flags", 0);
    xw_dict_end(&b);
    m.h = (mach_msg_header_t){.msgh_bits =
                                  MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE),
                              .msgh_size = sizeof(m.h) + b.len,
                              .msgh_id = XW_MSGH_ID_XPC | LAUNCHD_ROUTINE_XPC_CHECKIN,
                              .msgh_remote_port = SVCHOST_BOOTSTRAP_PORT,
                              .msgh_local_port = reply};
    kr = ipc_msg(&m, MACH_SEND_MSG | MACH_RCV_MSG | MACH_RCV_TIMEOUT, m.h.msgh_size, sizeof(m), reply, 500,
                 0, 0, 0);
    ipc_port_destroy(ipc_task_self(), reply);
    if (kr)
        return kr;
    xw_envelope env;
    if (xw_envelope_parse(&m, m.h.msgh_size, &env) || env.ndescs != 1 ||
        env.descs[0].disposition != MACH_MSG_TYPE_PORT_RECEIVE || !env.descs[0].obj) {
        ipc_msg_destroy(&m);
        return KERN_FAILURE;
    }
    mach_port_name_t listener = env.descs[0].obj;
    kr = dnssd_start(listener, ipc_service_send);
    if (kr)
        ipc_port_destroy(ipc_task_self(), listener);
    return kr;
}

const char *dnssd_live_listener_name(void) {
    const char *on = lsk_getenv("IOSWINE_DNSSD_LIVE");
    return on && on[0] == '1' && !on[1] ? "com.apple.dnssd.service" : LAUNCHD_TEST_LISTENER;
}
