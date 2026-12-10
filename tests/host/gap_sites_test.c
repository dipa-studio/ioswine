/* gap_sites_test.c: end-to-end check of the svchost [gap] site: a served service that answers
 * SVCHOST_ERR_UNKNOWN_MESSAGE produces exactly one
 *   [gap] kind=xpc-msg name=<service> detail=<hint>
 * line per distinct message shape, with the operation key, NSXPC selector
 * or key list as the hint; an unparsable payload reports its msgh_id.
 *
 * Build like the other svchost host tests (host-shim linux.h first, see
 * tools/host_tests.sh), plus gap_log.c with -DIOSW_GAP_HOST:
 *   run gap_sites_test -DIOSW_GAP_HOST tests/host/gap_sites_test.c $S/svchost.c $S/xpcwire.c $S/gap_log.c */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include "xpcwire.h"
#include "svchost.h"

static int g_fail, g_checks;
#define CHECK(c, ...) do { g_checks++; if (!(c)) { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
    printf(__VA_ARGS__); putchar('\n'); } } while (0)

int g_ipc_trace = 0;
const char *lsk_getenv(const char *name) { return getenv(name); }
mach_port_name_t ipc_task_self(void) { return 1; }
static uint32_t g_next_port = 0x1000;
mach_port_name_t ipc_svchost_port_create(void) { return g_next_port++; }
mach_port_name_t ipc_mach_reply_port(void) { return g_next_port++; }
struct ipc_port *ipc_port_from_name(mach_port_name_t name) { (void)name; return NULL; }
int ipc_port_deallocate(mach_port_t task, mach_port_name_t name) { (void)task; (void)name; return KERN_SUCCESS; }
int ipc_port_destroy(mach_port_t task, mach_port_name_t name) { (void)task; (void)name; return KERN_SUCCESS; }

/* bootstrap_register2: answer {"error": 0} in place. */
int ipc_msg(void *msg, uint64_t option, uint32_t send_size, uint32_t rcv_size,
            mach_port_name_t rcv_name, uint32_t timeout, mach_port_name_t notify,
            void *scatter, uint32_t scatter_size) {
    (void)option; (void)send_size; (void)rcv_size; (void)rcv_name; (void)timeout;
    (void)notify; (void)scatter; (void)scatter_size;
    mach_msg_header_t *hdr = (mach_msg_header_t *)msg;
    uint8_t body[64];
    xw_builder b;
    if (xw_builder_init(&b, body, sizeof(body)) != XW_OK || xw_dict_begin(&b) != XW_OK ||
        xw_dict_add_int64(&b, "error", 0) != XW_OK || xw_dict_end(&b) != XW_OK)
        return MACH_SEND_INVALID_DEST;
    uint32_t blen = xw_builder_len(&b);
    hdr->msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0);
    hdr->msgh_remote_port = hdr->msgh_local_port;
    hdr->msgh_local_port = MACH_PORT_NULL;
    hdr->msgh_size = (uint32_t)sizeof(mach_msg_header_t) + blen;
    hdr->msgh_id = 0x20000000u;
    memcpy((uint8_t *)msg + sizeof(mach_msg_header_t), body, blen);
    return MACH_MSG_SUCCESS;
}

static int unknown_handler(xw_reader *msg, xw_builder *reply, void *ctx) {
    (void)msg; (void)reply; (void)ctx;
    return SVCHOST_ERR_UNKNOWN_MESSAGE;
}

static char g_path[] = "/tmp/opencode/gap_sites_test.XXXXXX";
static int g_saved = -1;
static char g_out[8192];

static void capture_begin(void) {
    fflush(stderr);
    int fd = mkstemp(g_path);
    if (fd < 0) { strcpy(g_path, "gap_sites_test.XXXXXX"); fd = mkstemp(g_path); }
    if (fd < 0) { perror("mkstemp"); exit(2); }
    g_saved = dup(2);
    dup2(fd, 2);
    close(fd);
}

static void capture_end(void) {
    fflush(stderr);
    dup2(g_saved, 2);
    close(g_saved);
    FILE *f = fopen(g_path, "rb");
    size_t n = f ? fread(g_out, 1, sizeof(g_out) - 1, f) : 0;
    g_out[n] = '\0';
    if (f) fclose(f);
    unlink(g_path);
}

static mach_port_name_t g_port;

static void send_body(const uint8_t *body, uint32_t len, uint32_t id) {
    uint8_t msg[2048], rep[2048];
    uint32_t rep_size = 0;
    mach_msg_header_t *h = (mach_msg_header_t *)msg;
    memset(msg, 0, sizeof(mach_msg_header_t));
    h->msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE);
    h->msgh_remote_port = g_port;
    h->msgh_local_port = 0x7777;
    h->msgh_id = id;
    memcpy(msg + sizeof(*h), body, len);
    h->msgh_size = (uint32_t)(sizeof(*h) + len);
    CHECK(svchost_process_msg(h, h->msgh_size, rep, sizeof(rep), &rep_size) == 1, "dispatch");
}

static uint32_t build(uint8_t *buf, uint32_t cap, int shape) {
    xw_builder b;
    int r = xw_builder_init(&b, buf, cap);
    if (r == XW_OK) r = xw_dict_begin(&b);
    switch (shape) {
    case 0:
        if (r == XW_OK) r = xw_dict_add_string(&b, "CFPreferencesDomain", "com.example");
        if (r == XW_OK) r = xw_dict_add_int64(&b, "CFPreferencesOperation", 7);
        break;
    case 1:
        if (r == XW_OK) r = xw_dict_add_string(&b, "operation", "copyIcons with spaces");
        break;
    case 2:
        if (r == XW_OK) r = xw_dict_add_int64(&b, "alpha", 1);
        if (r == XW_OK) r = xw_dict_add_int64(&b, "beta", 2);
        if (r == XW_OK) r = xw_dict_add_int64(&b, "gamma", 3);
        if (r == XW_OK) r = xw_dict_add_int64(&b, "delta", 4);
        break;
    case 3: {
        /* bplist17 header plus an ASCII selector run, as NSXPC sends it. */
        static const uint8_t root[] = "bplist17\xd0\x7f\x10\x15" "fetchWidgets:withReply:\x00\x10\x05ping";
        if (r == XW_OK) r = xw_dict_add_data(&b, "root", root, sizeof(root) - 1);
        if (r == XW_OK) r = xw_dict_add_uint64(&b, "f", 1);
        break;
    }
    case 4:
        if (r == XW_OK) r = xw_dict_add_uint64(&b, "message", 42);
        break;
    case 5: {
        /* No selector-shaped run: the hint carries the root length. */
        static const uint8_t root[] = "bplist17\xd0\x10\x05" "ABCDE";
        if (r == XW_OK) r = xw_dict_add_data(&b, "root", root, sizeof(root) - 1);
        if (r == XW_OK) r = xw_dict_add_uint64(&b, "f", 1);
        break;
    }
    case 6: {
        /* BoardServices wraps the NSXPC message in a BSXPC dictionary. */
        static const uint8_t root[] = "bplist17\xd0\x7f\x10\x15" "fetchExtensions:reply:\x00";
        if (r == XW_OK) r = xw_dict_add_uint64(&b, "bsxpc_CID", 3);
        if (r == XW_OK) r = xw_dict_add_dict_begin(&b, "BSNSXPCMessage");
        if (r == XW_OK) r = xw_dict_add_data(&b, "root", root, sizeof(root) - 1);
        if (r == XW_OK) r = xw_dict_end(&b);
        break;
    }
    }
    if (r == XW_OK) r = xw_dict_end(&b);
    return r == XW_OK ? xw_builder_len(&b) : 0;
}

int main(void) {
    CHECK(svchost_init() == KERN_SUCCESS, "init");
    CHECK(svchost_register("com.example.gapd", unknown_handler, NULL, NULL) == KERN_SUCCESS, "register");
    g_port = svchost_lookup_port("com.example.gapd");
    CHECK(g_port != MACH_PORT_NULL, "port");

    uint8_t body[1024];
    capture_begin();
    for (int shape = 0; shape < 7; shape++) {
        uint32_t len = build(body, sizeof(body), shape);
        CHECK(len > 0, "build %d", shape);
        send_body(body, len, XW_MSGH_ID_XPC);
        send_body(body, len, XW_MSGH_ID_XPC); /* deduped */
    }
    static const uint8_t junk[] = "not an xpc payload";
    send_body(junk, sizeof(junk), 0x4321);
    capture_end();

    static const char *const want[] = {
        "[gap] kind=xpc-msg name=com.example.gapd detail=CFPreferencesOperation:7\n",
        "[gap] kind=xpc-msg name=com.example.gapd detail=operation:copyIcons_with_spaces\n",
        "[gap] kind=xpc-msg name=com.example.gapd detail=keys:alpha,beta,gamma\n",
        "[gap] kind=xpc-msg name=com.example.gapd detail=nsxpc:fetchWidgets:withReply:\n",
        "[gap] kind=xpc-msg name=com.example.gapd detail=message:42\n",
        "[gap] kind=xpc-msg name=com.example.gapd detail=nsxpc:len16\n",
        "[gap] kind=xpc-msg name=com.example.gapd detail=bsnsxpc:fetchExtensions:reply:\n",
        "[gap] kind=xpc-msg name=com.example.gapd detail=unparsed-id:0x4321\n",
    };
    int lines = 0;
    for (const char *p = g_out; *p; p++) lines += *p == '\n';
    for (unsigned i = 0; i < sizeof(want) / sizeof(want[0]); i++) {
        const char *hit = strstr(g_out, want[i]);
        CHECK(hit && !strstr(hit + 1, want[i]), "want once: %s", want[i]);
    }
    CHECK(lines == 8, "exactly one line per shape, got %d:\n%s", lines, g_out);

    if (g_fail) {
        printf("gap_sites_test: %d/%d checks FAILED\n%s", g_fail, g_checks, g_out);
        return 1;
    }
    printf("gap_sites_test: %d checks passed\n", g_checks);
    return 0;
}
