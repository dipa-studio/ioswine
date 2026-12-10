/* libFuzzer harness: every in-process daemon behind svchost_process_msg
 * (FrontBoard/RunningBoard fakes, LaunchServices, cfprefsd, MobileGestalt;
 * notifyd has its own ipc path and is not included). This is the path every XPC message from an app's
 * frameworks takes, so it covers the handlers' dictionary decoding (key
 * lookups, string copies into fixed buffers, NSXPC roots), not only the
 * wire reader.
 *
 * Input: byte 0 picks the service port, byte 1 the msgh_id flavour
 * (no-reply / wants-reply / launchd-like), the rest is the XPC body,
 * wrapped into a non-complex Mach message with a reply port. ipc.c is
 * replaced by the same stubs as tests/host/sim_test.c. */
#define _GNU_SOURCE
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include "xpcwire.h"
#include "bsxpc.h"
#include "svchost.h"
#include "fakeboard.h"
#include "fakerb.h"
#include "lsd.h"
#include "container.h"
#include "mg.h"
#include <fcntl.h>

int cfprefsd_init(void);
int mg_init(void);

int g_ipc_trace = 0;
uint32_t _getuid(void) { return 501; }
int _fcntl(int fd, int cmd, ...) { (void)fd; (void)cmd; return -1; }
const char *lsk_getenv(const char *name) { return getenv(name); }
mach_port_name_t ipc_task_self(void) { return 1; }
static uint32_t g_next_port = 0x1000;
mach_port_name_t ipc_svchost_port_create(void) { return g_next_port++; }
mach_port_name_t ipc_mach_reply_port(void) { return 0x7000; }
struct ipc_port *ipc_port_from_name(mach_port_name_t name) { (void)name; return NULL; }
int ipc_port_deallocate(mach_port_t task, mach_port_name_t name) { (void)task; (void)name; return KERN_SUCCESS; }
int ipc_port_destroy(mach_port_t task, mach_port_name_t name) { (void)task; (void)name; return KERN_SUCCESS; }
/* Every outgoing message (bootstrap register, notifications) "succeeds". */
int ipc_msg(void *msg, uint64_t option, uint32_t send_size, uint32_t rcv_size, mach_port_name_t rcv_name,
            uint32_t timeout, mach_port_name_t notify, void *scatter, uint32_t scatter_size) {
    (void)msg; (void)option; (void)send_size; (void)rcv_size; (void)rcv_name; (void)timeout;
    (void)notify; (void)scatter; (void)scatter_size;
    mach_msg_header_t *h = msg;
    if (option & 2) { /* send+receive (launchd register etc.): reply {"error": 0} in place */
        uint8_t body[64];
        xw_builder b;
        xw_builder_init(&b, body, sizeof body);
        xw_dict_begin(&b);
        xw_dict_add_int64(&b, "error", 0);
        xw_dict_end(&b);
        uint32_t blen = xw_builder_len(&b);
        mach_port_name_t reply = h->msgh_local_port;
        h->msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0);
        h->msgh_size = (uint32_t)sizeof(*h) + blen;
        h->msgh_remote_port = reply;
        h->msgh_local_port = MACH_PORT_NULL;
        h->msgh_voucher_port = MACH_PORT_NULL;
        h->msgh_id = 0x20000000u;
        memcpy((uint8_t *)msg + sizeof(*h), body, blen);
    }
    return MACH_MSG_SUCCESS;
}

/* lsk file I/O (bsd.c on device), as in tests/host/mg_test.c */
static int d2l_flags(int flags) {
    int lf = flags & 3;
    if (flags & 0x0004) lf |= 04000;
    if (flags & 0x0008) lf |= 02000;
    if (flags & 0x0200) lf |= 0100;
    if (flags & 0x0400) lf |= 01000;
    if (flags & 0x0800) lf |= 0200;
    return lf;
}
int lsk_open(const char *path, int flags, ...) {
    int mode = 0;
    if (flags & 0x0200) { va_list ap; va_start(ap, flags); mode = va_arg(ap, int); va_end(ap); }
    return open(path, d2l_flags(flags), mode);
}
int64_t lsk_read(int fd, void *buf, size_t count) { return (int64_t)read(fd, buf, count); }
int64_t lsk_write(int fd, const void *buf, size_t count) { return (int64_t)write(fd, buf, count); }
int lsk_close(int fd) { return close(fd); }
int lsk_mkdir(const char *path, int mode) { return mkdir(path, (mode_t)mode); }

static uint32_t g_ports_lo, g_ports_hi;

int LLVMFuzzerInitialize(int *argc, char ***argv) {
    (void)argc; (void)argv;
    char home[256];
    snprintf(home, sizeof home, "/tmp/svchost-fuzz-%d", (int)getpid());
    mkdir(home, 0700);
    setenv("HOME", home, 1);
    setenv("CFFIXED_USER_HOME", home, 1);
    const char *apple[] = { "executable_path=tests/host/fixtures/ProfileReader.app/Reader", NULL };
    g_ports_lo = g_next_port;
    lsd_load_main_bundle(apple);
    lsd_init();
    fakeboard_init();
    fakerb_init();
    fakeboard_set_self_pid(4242);
    fakerb_set_self_pid(4242);
    cfprefsd_init();
    mg_init();
    g_ports_hi = g_next_port;
    fprintf(stderr, "svchost_fuzz: %u service ports (0x%x..0x%x)\n", g_ports_hi - g_ports_lo, g_ports_lo, g_ports_hi);
    return 0;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size < 2 || size > 60000) return 0;
    uint32_t nports = g_ports_hi - g_ports_lo;
    if (!nports) return 0;
    static const uint32_t ids[4] = { 0x10000000u, 0x40000000u, 0x20000000u, 0x100000ccu };
    size_t body = size - 2;
    uint32_t msg_size = (uint32_t)((sizeof(mach_msg_header_t) + body + 3) & ~3u);
    uint8_t *m = calloc(1, msg_size);
    mach_msg_header_t *h = (mach_msg_header_t *)m;
    h->msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, (data[1] & 4) ? 0 : MACH_MSG_TYPE_MAKE_SEND_ONCE);
    h->msgh_size = msg_size;
    h->msgh_remote_port = g_ports_lo + data[0] % nports;
    h->msgh_local_port = (data[1] & 4) ? MACH_PORT_NULL : 0x3000;
    h->msgh_id = ids[data[1] & 3];
    memcpy(m + sizeof(*h), data + 2, body);
    static uint8_t reply[65536];
    uint32_t out = 0;
    svchost_process_msg(h, msg_size, reply, sizeof reply, &out);
    if (out > sizeof reply) abort();
    free(m);
    return 0;
}
