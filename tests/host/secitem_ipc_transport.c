/* Host transport for secitem_test.c. Real bootstrap registration, securityd
 * dispatch and receive queue; only time, VM and unrelated kobjects are stubs. */
#include <assert.h>
#include <pthread.h>
#include <stdlib.h>
#include <time.h>
#include "svchost.h"

const char *lsk_getenv(const char *name) { return getenv(name); }
uint32_t _getuid(void) { return 501; }
uint64_t _mach_absolute_time(void) {
    struct timespec now;
    assert(!clock_gettime(CLOCK_MONOTONIC, &now));
    return (uint64_t)now.tv_sec * 1000000000 + now.tv_nsec;
}
int _mach_timebase_info(uint32_t *p) { p[0] = p[1] = 1; return 0; }
int _mach_vm_allocate(uint32_t t, uint64_t *a, uint64_t n, int f) { abort(); }
int _mach_vm_deallocate(uint32_t t, uint64_t a, uint64_t n) { abort(); }
int hidsys_is_enabled(void) { return 0; }
static mach_port_name_t conn, service_port, endpoint;
void fakeboard_note_w00t(uint32_t service, uint32_t ep) {
    assert(service == service_port && ep == endpoint);
}
int fakeboard_next_callout(uint8_t *b, uint32_t cap, uint32_t *n, uint32_t *id) { return 0; }
void snapshot_init(void) {}
void carender_init(void) {}
#define UNUSED_SERVICE(fn) int fn(const mach_msg_header_t *h, uint32_t n, uint8_t *b, \
                                  uint32_t cap, uint32_t *out) { abort(); }
UNUSED_SERVICE(iokit_process_msg)
UNUSED_SERVICE(bks_display_process_msg)
UNUSED_SERVICE(hidsys_process_msg)
UNUSED_SERVICE(notifyd_process_msg)

static pthread_once_t connect_once = PTHREAD_ONCE_INIT;

static void connect_securityd(void) {
    conn = ipc_mach_reply_port();
    endpoint = ipc_mach_reply_port();
    service_port = svchost_lookup_port("com.apple.securityd");
    assert(conn && endpoint && service_port);
    assert(!ipc_port_insert_right(ipc_task_self(), conn, conn, MACH_MSG_TYPE_MAKE_SEND));
    assert(!ipc_port_insert_right(ipc_task_self(), endpoint, endpoint, MACH_MSG_TYPE_MAKE_SEND));
    uint32_t hello[13] = {0};
    mach_msg_header_t *h = (void *)hello;
    h->msgh_bits = MACH_MSGH_BITS_COMPLEX | MACH_MSG_TYPE_COPY_SEND;
    h->msgh_size = sizeof(hello);
    h->msgh_id = 0x77303074;
    h->msgh_remote_port = service_port;
    hello[6] = 2;
    mach_msg_port_descriptor_t *d = (void *)&hello[7];
    d->name = conn;
    d->disposition = MACH_MSG_TYPE_MOVE_RECEIVE;
    d[1].name = endpoint;
    d[1].disposition = MACH_MSG_TYPE_MOVE_SEND;
    assert(!ipc_msg(h, MACH_SEND_MSG, sizeof(hello), 0, 0, 0, 0, NULL, 0));
}

uint8_t *secitem_ipc_exchange(mach_msg_header_t *req, uint32_t *n) {
    pthread_once(&connect_once, connect_securityd);
    mach_port_name_t port = ipc_mach_reply_port();
    assert(port);
    req->msgh_local_port = port;
    static _Thread_local unsigned exchanges;
    if (++exchanges % 2) req->msgh_remote_port = conn;
    assert(!ipc_msg(req, MACH_SEND_MSG, req->msgh_size, 0, 0, 0, 0, NULL, 0));
    unsigned opts = MACH_RCV_MSG | MACH_RCV_LARGE | MACH_RCV_TIMEOUT;
    unsigned cap = 1024;
    mach_msg_header_t *reply = malloc(cap);
    assert(reply);
    int rc = ipc_msg(reply, opts, 0, cap, port, 0, 0, NULL, 0);
    if (rc == MACH_RCV_TOO_LARGE) {
        /* Grow only to the size advertised by the real receive queue. */
        cap = reply->msgh_size;
        assert(cap > 1024 && cap == ipc_port_peek_size(port) + 8);
        free(reply);
        reply = malloc(cap);
        assert(reply);
        rc = ipc_msg(reply, opts, 0, cap, port, 0, 0, NULL, 0);
    }
    assert(!rc && reply->msgh_size + 8 <= cap && reply->msgh_local_port == port);
    assert(!ipc_port_peek_size(port));
    assert(!ipc_port_destroy(ipc_task_self(), port));
    *n = reply->msgh_size;
    return (uint8_t *)reply;
}
