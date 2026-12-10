/* Two early requests in the stock Mach FIFO, before listener copyout. */
#define main named_listener_test_main
#include "launchd_listener_test.c"
#undef main
#include "dnssd_client.h"

const char *lsk_getenv(const char *name) {
    return !strcmp(name, "IOSWINE_DNSSD_LIVE") ? "1" : NULL;
}
int svchost_init(void) {
    return KERN_SUCCESS;
}
int dnssd_live_init(void);

int main(int argc, char **argv) {
    alarm(6);
    reply = new_receiver();
    mach_port_name_t l = 0;
    int actual_init = argc == 2 && !strcmp(argv[1], "--bootstrap");
    if (actual_init)
        assert(!dnssd_live_init());
    else {
        request(LAUNCHD_ROUTINE_XPC_CHECKIN, "com.apple.dnssd.service", 6, 0, 0, reply);
        l = receive_reply(0, MACH_MSG_TYPE_PORT_RECEIVE);
    }
    mach_port_name_t e[2], a[2], c[2];
    struct ipc_port *owned[4];
    for (unsigned i = 0; i < 2; i++) {
        request(LAUNCHD_ROUTINE_XPC_LOOKUP, "com.apple.dnssd.service", 6, 0, 0, reply);
        mach_port_name_t destination = receive_reply(0, MACH_MSG_TYPE_PORT_SEND);
        c[i] = dnssd_client_handshake(destination, &e[i]);
        a[i] = new_receiver();
        submit_start(c[i], a[i]);
        assert(!ipc_port_deallocate(0, destination));
        owned[2 * i] = ipc_port_from_name(c[i]);
        owned[2 * i + 1] = ipc_port_from_name(e[i]);
    }
    if (!actual_init)
        assert(!dnssd_start(l, ipc_service_send));
    for (unsigned i = 0; i < 2; i++) {
        received(a[i], 0);
        received(e[i], 1);
        assert(!ipc_port_deallocate(0, c[i]));
        assert(!ipc_port_destroy(0, e[i]));
        assert(!ipc_port_destroy(0, a[i]));
    }
    for (unsigned tries = 0;; tries++) {
        ipc_lock();
        unsigned live = 0;
        for (unsigned i = 0; i < 4; i++)
            live += owned[i]->in_use;
        ipc_unlock();
        if (!live)
            break;
        assert(tries < 1000);
        usleep(1000);
    }
    puts(actual_init ? "PASS: live bootstrap registration, independent Mach replies, peer rights retired"
                     : "PASS: two queued w00t handshakes, same ID on separate peers, real Mach replies and "
                       "independent localhost events; peer ports reclaimed");
}
