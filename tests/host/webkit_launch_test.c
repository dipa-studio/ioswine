/* webkit_launch_test.c: host test for the opt-in WebKit helper launch
 * support (082 Track B phase 2) in lsd.c, fakerb.c and svchost.c.
 *
 * Drives the real lsd.c / fakerb.c / svchost.c / xpcwire.c with the
 * observed 23G90 wire shapes:
 *   1. lsd helper registry, whole-identifier matching and the
 *      IOSWINE_WEBKIT_HELPER switch (env "1" only, test override).
 *   2. lsd placeholder dict lookup (operation 1, bundleIdentifier) and
 *      the measured NSXPC redacted appex selector on com.apple.lsd.mapdb,
 *      each with the switch off (negative control: unchanged error) and on.
 *   3. RunningBoard executeLaunchRequest:error: on the native RBS wire
 *      ({"rbs_selector", "rbs_argument_0": RBSLaunchRequest}) through the
 *      live svchost path and the fakerb_process_msg kobject entry:
 *      request decoding into fakerb_launch_spec, the spawn hook contract,
 *      and the reply {"return-value": RBSProcessHandle,
 *      "assertion-identifier": RBSAssertionIdentifier,
 *      "managed-endpoint-by-launch-identifier": {id: RBSMachEndpoint}}
 *      with one real port descriptor per endpoint.
 *   4. Negative controls: switch off, no hook, failing hook, missing
 *      endpoint, non-WebKit identity, malformed request, too many
 *      identifiers and an oversized identity (hook never called).
 *   5. xw_envelope_finish_reply in-place descriptor insertion.
 */
#define _POSIX_C_SOURCE 200809L
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "xpcwire.h"
#include "bsxpc.h"
#include "svchost.h"
#include "fakerb.h"
#include "fakeboard_names.h"
#include "launchd.h"
#include "lsd.h"
#include "lsd_names.h"
#include "container.h"

#define T_SELF_PID 777u
#define T_HOST_PID 4242u
#define T_REPLY_PORT ((mach_port_name_t)0x3001)
#define T_MSGH_WANTS_REPLY 0x40000000u
#define T_MSGH_ONE_WAY 0x10000000u
#define T_TOKEN_A 0x0000000500000011ull /* opaque ipc_desc_store_port token */
#define T_TOKEN_B 0x0000000600000022ull

/* ------------------------------------------------------------------ */
/* ipc stubs (no ipc.c on host), same set as sim_test.c.               */
/* ------------------------------------------------------------------ */

int g_ipc_trace = 0;
uint32_t _getuid(void) { return 501; }
int _fcntl(int fd, int cmd, ...) { (void)fd; (void)cmd; return -1; }
const char *lsk_getenv(const char *name) { return getenv(name); }
mach_port_name_t ipc_task_self(void) { return 1; }
static uint32_t g_next_port = 0x1000;
mach_port_name_t ipc_svchost_port_create(void) { return g_next_port++; }
mach_port_name_t ipc_mach_reply_port(void) { return g_next_port++; }
struct ipc_port *ipc_port_from_name(mach_port_name_t name) { (void)name; return NULL; }
int ipc_port_deallocate(mach_port_t task, mach_port_name_t name) { (void)task; (void)name; return 0; }
int ipc_port_destroy(mach_port_t task, mach_port_name_t name) { (void)task; (void)name; return 0; }

/* Only bootstrap_register2 (svchost self registration) is emulated. */
int ipc_msg(void *msg, uint64_t option, uint32_t send_size, uint32_t rcv_size,
            mach_port_name_t rcv_name, uint32_t timeout, mach_port_name_t notify,
            void *scatter, uint32_t scatter_size) {
    mach_msg_header_t *hdr = (mach_msg_header_t *)msg;
    uint8_t body[64];
    xw_builder b;
    mach_port_name_t reply_port = hdr->msgh_local_port;
    (void)option; (void)send_size; (void)rcv_size; (void)rcv_name;
    (void)timeout; (void)notify; (void)scatter; (void)scatter_size;
    if ((hdr->msgh_id & 0xffffffu) != LAUNCHD_ROUTINE_REGISTER) return MACH_SEND_INVALID_DEST;
    if (xw_builder_init(&b, body, sizeof(body)) || xw_dict_begin(&b) ||
        xw_dict_add_int64(&b, "error", 0) || xw_dict_end(&b))
        return MACH_SEND_INVALID_DEST;
    hdr->msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0);
    hdr->msgh_size = (uint32_t)sizeof(mach_msg_header_t) + xw_builder_len(&b);
    hdr->msgh_remote_port = reply_port;
    hdr->msgh_local_port = MACH_PORT_NULL;
    hdr->msgh_voucher_port = MACH_PORT_NULL;
    hdr->msgh_id = 0x20000000u;
    memcpy((uint8_t *)msg + sizeof(mach_msg_header_t), body, xw_builder_len(&b));
    return MACH_MSG_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* Harness.                                                            */
/* ------------------------------------------------------------------ */

static int g_checks, g_failures;
#define CHECK(c) do { g_checks++; if (!(c)) { g_failures++; \
    printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)
#define CHECK_RC(rc) CHECK((rc) == XW_OK)

static void put32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static uint32_t get32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t get64(const uint8_t *p) {
    return (uint64_t)get32(p) | ((uint64_t)get32(p + 4) << 32);
}

typedef int (*entry_fn)(const mach_msg_header_t *, uint32_t, uint8_t *, uint32_t, uint32_t *);

static int deliver(entry_fn entry, mach_port_name_t dest, uint32_t msgh_id,
                   const uint8_t *body, uint32_t body_len,
                   uint8_t *reply, uint32_t cap, uint32_t *reply_size) {
    uint8_t msg[8192];
    uint32_t total = (uint32_t)sizeof(mach_msg_header_t) + body_len;
    if (total > sizeof(msg)) return -1;
    put32(msg + 0, 0x1513u);
    put32(msg + 4, total);
    put32(msg + 8, dest);
    put32(msg + 12, T_REPLY_PORT);
    put32(msg + 16, 0);
    put32(msg + 20, msgh_id);
    memcpy(msg + sizeof(mach_msg_header_t), body, body_len);
    *reply_size = 0;
    return entry((const mach_msg_header_t *)msg, total, reply, cap, reply_size);
}

static int parse(const uint8_t *buf, uint32_t size, xw_envelope *env, xw_reader *rd) {
    int rc = xw_envelope_parse(buf, size, env);
    if (rc) return rc;
    memset(rd, 0, sizeof(*rd));
    return xw_reader_init(rd, env->payload, env->payload_len, env->descs, env->ndescs);
}

static const char *vstr(const xw_value *dict, const char *key) {
    xw_value v;
    const char *s = NULL;
    uint32_t len = 0;
    if (xw_dict_find_v(dict, key, &v) || xw_as_string(&v, &s, &len)) return NULL;
    return s;
}

static int is_empty_dict(xw_reader *rd) {
    xw_dict_iter it;
    const char *k;
    xw_value v;
    return xw_dict_iter_init(rd, &it) == XW_OK && xw_dict_next(&it, &k, &v) == 0;
}

static int64_t reply_error(xw_reader *rd) {
    xw_value v;
    int64_t e = -1;
    if (xw_dict_find(rd, "error", &v) || xw_as_int64(&v, &e)) return -1;
    return e;
}

/* ------------------------------------------------------------------ */
/* 23G90 vector builders.                                              */
/* ------------------------------------------------------------------ */

typedef struct {
    const char *bundle_identifier;   /* "_bundleIdentifier" or NULL */
    const char *identity_blob_id;    /* bundle id inside _extensionIdentity */
    uint32_t identity_pad;           /* extra blob bytes (oversize test) */
    int n_ids;
    const char *ids[6];
    int with_identity;
    const char *request_class;
} launch_vec;

/* {"rbs_selector": "executeLaunchRequest:error:", "rbs_argument_0":
 *  {"bsx_class": "RBSLaunchRequest", "_context": {"bsx_class":
 *  "RBSLaunchContext", "_identity": RBSExtensionProcessIdentity, ...}}}
 * Keys from -[RBSLaunchRequest encodeWithRBSXPCCoder:] (0x18f002f14) and
 * -[RBSLaunchContext encodeWithRBSXPCCoder:] (0x18f001f1c); identity keys
 * from -[RBSExtensionProcessIdentity encodeWithRBSXPCCoder:] (0x18f03a53c). */
static uint32_t build_launch(uint8_t *buf, uint32_t cap, const launch_vec *lv) {
    xw_builder b;
    uint8_t blob[1200];
    uint32_t blob_len = 0;
    int r = xw_builder_init(&b, buf, cap);
    memset(blob, 0xa5, sizeof(blob));
    if (lv->identity_blob_id) {
        size_t n = strlen(lv->identity_blob_id);
        blob[0] = 0x02; blob[1] = (uint8_t)n;
        memcpy(blob + 2, lv->identity_blob_id, n);
        blob_len = (uint32_t)(2 + n + 6);
    }
    blob_len += lv->identity_pad;
    if (blob_len > sizeof(blob)) blob_len = sizeof(blob);
    if (!r) r = xw_dict_begin(&b);
    if (!r) r = xw_dict_add_string(&b, FAKERB_RBS_KEY_SELECTOR, FAKERB_RBS_SEL_EXECUTE_LAUNCH);
    if (!r) r = xw_dict_add_dict_begin(&b, FAKERB_RBS_KEY_ARG0);
    if (!r) r = xw_dict_add_string(&b, "bsx_class", lv->request_class ? lv->request_class : "RBSLaunchRequest");
    if (!r) r = xw_dict_add_dict_begin(&b, "_context");
    if (!r) r = xw_dict_add_string(&b, "bsx_class", "RBSLaunchContext");
    if (!r && lv->with_identity) {
        r = xw_dict_add_dict_begin(&b, "_identity");
        if (!r) r = xw_dict_add_string(&b, "bsx_class", "RBSExtensionProcessIdentity");
        if (!r) r = xw_dict_add_data(&b, "_extensionIdentity", blob, blob_len);
        if (!r) r = xw_dict_add_dict_begin(&b, "_hostIdentity");
        if (!r) r = xw_dict_add_string(&b, "bsx_class", "RBSEmbeddedAppProcessIdentity");
        if (!r) r = xw_dict_add_string(&b, "_embeddedApplicationIdentifier", "org.ioswine.fixture.webviewprobe");
        if (!r) r = xw_dict_end(&b);
        if (!r) r = xw_dict_add_dict_begin(&b, "_hostIdentifier");
        if (!r) r = xw_dict_add_string(&b, "bsx_class", "RBSProcessInstance");
        if (!r) r = xw_dict_add_int64(&b, "_pid", T_HOST_PID);
        if (!r) r = xw_dict_end(&b);
        if (!r) r = xw_dict_end(&b);
    }
    if (!r && lv->bundle_identifier) r = xw_dict_add_string(&b, "_bundleIdentifier", lv->bundle_identifier);
    if (!r) r = xw_dict_add_uint64(&b, "_hostPid", T_HOST_PID);
    if (!r) r = xw_dict_add_uint64(&b, "_executionOptions", 0);
    if (!r) r = xw_dict_add_string(&b, "_explanation", "Launching extension");
    if (!r) r = xw_dict_add_uint64(&b, "_spawnType", 0);
    if (!r) r = xw_dict_add_array_begin(&b, "_managedEndpointLaunchIdentifiers");
    for (int i = 0; !r && i < lv->n_ids; i++) r = xw_add_string(&b, lv->ids[i]);
    if (!r) r = xw_array_end(&b);
    if (!r) r = xw_dict_end(&b);
    if (!r) r = xw_dict_end(&b);
    if (!r) r = xw_dict_end(&b);
    return r ? 0 : xw_builder_len(&b);
}

/* ------------------------------------------------------------------ */
/* Spawn hook fixture.                                                 */
/* ------------------------------------------------------------------ */

static struct {
    int calls;
    int fail;
    int zero_endpoint;
    uint32_t next_pid;
    char bundle_id[128];
    char extension_point[128];
    char ids[FAKERB_LAUNCH_MAX_IDENTIFIERS][FAKERB_LAUNCH_ID_MAX + 1];
    uint32_t n_ids;
    uint32_t host_pid;
    uint32_t launch_seq;
    int env_jit_off;
    void *ctx_seen;
} g_hook;

static int test_hook(void *ctx, const fakerb_launch_spec *spec, fakerb_launch_result *out) {
    g_hook.calls++;
    g_hook.ctx_seen = ctx;
    snprintf(g_hook.bundle_id, sizeof(g_hook.bundle_id), "%s", spec->bundle_id);
    snprintf(g_hook.extension_point, sizeof(g_hook.extension_point), "%s", spec->extension_point);
    g_hook.n_ids = spec->n_launch_identifiers;
    for (uint32_t i = 0; i < spec->n_launch_identifiers; i++)
        snprintf(g_hook.ids[i], sizeof(g_hook.ids[i]), "%s", spec->launch_identifiers[i]);
    g_hook.host_pid = spec->host_pid;
    g_hook.launch_seq = spec->launch_seq;
    g_hook.env_jit_off = 0;
    for (const char *const *e = spec->env; e && *e; e++) {
        if (!strcmp(*e, "JavaScriptCoreUseJIT=0")) g_hook.env_jit_off |= 1;
        if (!strcmp(*e, "JSC_useJIT=0")) g_hook.env_jit_off |= 2;
    }
    if (g_hook.fail) return -1;
    out->pid = g_hook.next_pid++;
    out->endpoint_disposition = MACH_MSG_TYPE_MOVE_SEND;
    out->endpoints[0] = T_TOKEN_A;
    out->endpoints[1] = T_TOKEN_B;
    if (g_hook.zero_endpoint) out->endpoints[0] = 0;
    return 0;
}

/* ------------------------------------------------------------------ */
/* 1. Registry and switch.                                             */
/* ------------------------------------------------------------------ */

static void test_registry(void) {
    const lsd_appex_info *h;
    static const uint8_t blob1[] = "\x02\x1b" "com.apple.WebKit.Networking\x00";
    static const uint8_t blob2[] = "com.apple.WebKit.WebContentX";
    static const uint8_t blob3[] = "xcom.apple.WebKit.GPU";
    static const uint8_t blob4[] = "com.apple.WebKit.WebContent.Development";
    static const uint8_t blob5[] = "[com.apple.WebKit.GPU]";

    CHECK(lsd_webkit_helper_at(3) == NULL);
    h = lsd_webkit_helper_lookup("com.apple.WebKit.WebContent");
    CHECK(h && !strcmp(h->extension_point, "com.apple.web-browser-engine.content"));
    h = lsd_webkit_helper_lookup("com.apple.WebKit.Networking");
    CHECK(h && !strcmp(h->extension_point, "com.apple.web-browser-engine.networking"));
    h = lsd_webkit_helper_lookup("com.apple.WebKit.GPU");
    CHECK(h && !strcmp(h->extension_point, "com.apple.web-browser-engine.rendering"));
    CHECK(h && !strcmp(h->bundle_path,
                       "/System/Library/Frameworks/WebKit.framework/XPCServices/com.apple.WebKit.GPU.xpc"));
    CHECK(lsd_webkit_helper_lookup("com.apple.WebKit.Model") == NULL);
    CHECK(lsd_webkit_helper_lookup("com.apple.webkit.webcontent") == NULL);
    CHECK(lsd_webkit_helper_lookup(NULL) == NULL);

    h = lsd_webkit_helper_find_in(blob1, sizeof(blob1) - 1);
    CHECK(h && !strcmp(h->bundle_id, "com.apple.WebKit.Networking"));
    CHECK(lsd_webkit_helper_find_in(blob2, sizeof(blob2) - 1) == NULL);
    CHECK(lsd_webkit_helper_find_in(blob3, sizeof(blob3) - 1) == NULL);
    CHECK(lsd_webkit_helper_find_in(blob4, sizeof(blob4) - 1) == NULL);
    h = lsd_webkit_helper_find_in(blob5, sizeof(blob5) - 1);
    CHECK(h && !strcmp(h->bundle_id, "com.apple.WebKit.GPU"));
    CHECK(lsd_webkit_helper_find_in(NULL, 10) == NULL);

    lsd_webkit_helper_set_override(-1);
    unsetenv(LSD_WEBKIT_HELPER_ENV);
    CHECK(lsd_webkit_helper_enabled() == 0);
    setenv(LSD_WEBKIT_HELPER_ENV, "0", 1);
    CHECK(lsd_webkit_helper_enabled() == 0);
    setenv(LSD_WEBKIT_HELPER_ENV, "10", 1);
    CHECK(lsd_webkit_helper_enabled() == 0);
    setenv(LSD_WEBKIT_HELPER_ENV, "1", 1);
    CHECK(lsd_webkit_helper_enabled() == 1);
    lsd_webkit_helper_set_override(0);
    CHECK(lsd_webkit_helper_enabled() == 0);
    lsd_webkit_helper_set_override(1);
    unsetenv(LSD_WEBKIT_HELPER_ENV);
    CHECK(lsd_webkit_helper_enabled() == 1);
    lsd_webkit_helper_set_override(-1);
    CHECK(lsd_webkit_helper_enabled() == 0);
    printf("registry + switch: done\n");
}

/* ------------------------------------------------------------------ */
/* 2. LaunchServices answers.                                          */
/* ------------------------------------------------------------------ */

static int run_lsd(const uint8_t *body, uint32_t len, uint8_t *out, uint32_t cap, xw_reader *rep) {
    xw_reader rd = {0};
    xw_builder b;
    int hr;
    if (xw_reader_init(&rd, body, len, NULL, 0) || xw_builder_init(&b, out, cap)) return -100;
    hr = lsd_svchost_handler(&rd, &b, NULL);
    if (hr == 0) {
        memset(rep, 0, sizeof(*rep));
        if (xw_reader_init(rep, out, xw_builder_len(&b), NULL, 0)) return -101;
    }
    return hr;
}

static void check_appex_record(xw_reader *rep, const char *id, const char *point) {
    xw_value root, v;
    int bval = -1;
    CHECK(xw_reader_root(rep, &root) == XW_OK);
    CHECK(reply_error(rep) == 0);
    const char *s = vstr(&root, LSD_KEY_BUNDLE_ID);
    CHECK(s && !strcmp(s, id));
    s = vstr(&root, LSD_REC_EXTENSION_POINT);
    CHECK(s && !strcmp(s, point));
    s = vstr(&root, LSD_REC_PACKAGE_TYPE);
    CHECK(s && !strcmp(s, "XPC!"));
    s = vstr(&root, LSD_REC_BUNDLE_URL);
    CHECK(s && !strncmp(s, "file:///System/Library/Frameworks/WebKit.framework/XPCServices/", 63));
    CHECK(xw_dict_find_v(&root, LSD_REC_IS_APPEX, &v) == XW_OK && xw_as_bool(&v, &bval) == XW_OK && bval == 1);
    CHECK(xw_dict_find_v(&root, LSD_REC_IS_LAUNCHABLE, &v) == XW_OK && xw_as_bool(&v, &bval) == XW_OK && bval == 0);
}

static uint32_t build_op_record(uint8_t *buf, uint32_t cap, const char *bid) {
    xw_builder b;
    if (xw_builder_init(&b, buf, cap) || xw_dict_begin(&b) ||
        xw_dict_add_int64(&b, LSD_KEY_OPERATION, LSD_OP_RECORD) ||
        xw_dict_add_string(&b, LSD_KEY_BUNDLE_ID, bid) || xw_dict_end(&b))
        return 0;
    return xw_builder_len(&b);
}

/* NSXPC invocation body as Foundation sends it: the bplist17 "root" data
 * holds the selector and its string arguments inline. */
static uint32_t build_nsxpc(uint8_t *buf, uint32_t cap, const char *sel, const char *bid) {
    uint8_t root[512];
    size_t n = 0, l;
    xw_builder b;
    memcpy(root, "bplist17", 8); n = 8;
    root[n++] = 0x7f;
    l = strlen(sel); memcpy(root + n, sel, l); n += l; root[n++] = 0;
    root[n++] = 0xe0; /* nil UUID */
    root[n++] = 0xe0; /* nil node */
    root[n++] = 0x5f;
    l = strlen(bid); memcpy(root + n, bid, l); n += l; root[n++] = 0;
    root[n++] = 0x13; /* platform 2 */
    if (xw_builder_init(&b, buf, cap) || xw_dict_begin(&b) ||
        xw_dict_add_data(&b, "root", root, (uint32_t)n) ||
        xw_dict_add_uint64(&b, "proxynum", 1) ||
        xw_dict_add_string(&b, "replysig", "v24@?0@\"LSApplicationExtensionRecord\"8@\"NSError\"16") ||
        xw_dict_add_uint64(&b, "sequence", 7) ||
        xw_dict_add_uint64(&b, "f", 0x21) || xw_dict_end(&b))
        return 0;
    return xw_builder_len(&b);
}

static void test_lsd(void) {
    uint8_t body[1024], out[1024];
    xw_reader rep;
    uint32_t n;
    const lsd_appex_info *h;

    for (unsigned i = 0; i < LSD_WEBKIT_HELPER_COUNT; i++) {
        h = lsd_webkit_helper_at(i);
        n = build_op_record(body, sizeof(body), h->bundle_id);
        CHECK(n > 0);
        lsd_webkit_helper_set_override(0);
        CHECK(run_lsd(body, n, out, sizeof(out), &rep) == SVCHOST_ERR_UNKNOWN_MESSAGE);
        lsd_webkit_helper_set_override(1);
        CHECK(run_lsd(body, n, out, sizeof(out), &rep) == 0);
        check_appex_record(&rep, h->bundle_id, h->extension_point);
    }
    /* Other ids stay unknown with the switch on. */
    n = build_op_record(body, sizeof(body), "com.apple.WebKit.Model");
    CHECK(run_lsd(body, n, out, sizeof(out), &rep) == SVCHOST_ERR_UNKNOWN_MESSAGE);

    /* Measured redacted NSXPC lookup (com.apple.lsd.mapdb). */
    n = build_nsxpc(body, sizeof(body), LSD_NSXPC_SEL_REDACTED_APPEX, "com.apple.WebKit.Networking");
    CHECK(n > 0);
    lsd_webkit_helper_set_override(0);
    CHECK(run_lsd(body, n, out, sizeof(out), &rep) == SVCHOST_ERR_UNKNOWN_MESSAGE);
    lsd_webkit_helper_set_override(1);
    CHECK(run_lsd(body, n, out, sizeof(out), &rep) == 0);
    check_appex_record(&rep, "com.apple.WebKit.Networking", "com.apple.web-browser-engine.networking");
    n = build_nsxpc(body, sizeof(body), LSD_NSXPC_SEL_REDACTED_APPEX, "com.example.Other");
    CHECK(run_lsd(body, n, out, sizeof(out), &rep) == SVCHOST_ERR_UNKNOWN_MESSAGE);
    /* A different selector naming a helper is not an appex lookup. */
    n = build_nsxpc(body, sizeof(body), "getServerStoreBlockingWithCompletionHandler:",
                    "com.apple.WebKit.WebContent");
    CHECK(run_lsd(body, n, out, sizeof(out), &rep) == SVCHOST_ERR_UNKNOWN_MESSAGE);
    lsd_webkit_helper_set_override(-1);
    printf("lsd: done\n");
}

/* ------------------------------------------------------------------ */
/* 3/4. RunningBoard executeLaunchRequest:error:.                      */
/* ------------------------------------------------------------------ */

static mach_port_name_t g_rb_port;

/* Expect the pre-082 nil response: an empty dict, no descriptors. */
static void expect_nil(const uint8_t *reply, uint32_t size) {
    xw_envelope env;
    xw_reader rd;
    CHECK(size > sizeof(mach_msg_header_t));
    CHECK(parse(reply, size, &env, &rd) == XW_OK);
    CHECK(env.ndescs == 0 && (env.bits & XW_MSGH_BITS_COMPLEX) == 0);
    CHECK(is_empty_dict(&rd));
}

/* A bare send-once notification: libxpc fails the synchronous send, so
 * RBSLaunchResponse carries an error instead of neither handle nor error. */
static void expect_dead_reply(const uint8_t *reply, uint32_t size) {
    CHECK(size == sizeof(mach_msg_header_t));
    CHECK(((const mach_msg_header_t *)reply)->msgh_id == MACH_NOTIFY_SEND_ONCE);
    CHECK(((const mach_msg_header_t *)reply)->msgh_size == sizeof(mach_msg_header_t));
}

static void check_launch_reply(const uint8_t *reply, uint32_t size, uint32_t pid,
                               uint32_t assertion, int n_ids, const char *const *ids,
                               const char *blob_id) {
    xw_envelope env;
    xw_reader rd;
    xw_value root, rv, ident, ai, eps, ep, v;
    const uint8_t *data = NULL;
    uint32_t dlen = 0, dd = 0, desc = 99;
    uint64_t u = 0;
    int64_t i64 = 0;
    int bval = -1;

    CHECK(size >= sizeof(mach_msg_header_t) + 4 + 12u * (uint32_t)n_ids);
    CHECK((get32(reply) & XW_MSGH_BITS_COMPLEX) != 0);
    CHECK((get32(reply) & 0xffu) == MACH_MSG_TYPE_MOVE_SEND_ONCE);
    CHECK(get32(reply + 4) == size);
    CHECK(get32(reply + 8) == T_REPLY_PORT);
    CHECK(get32(reply + 20) == 0x20000000u);
    CHECK(get32(reply + 24) == (uint32_t)n_ids);
    for (int i = 0; i < n_ids; i++) {
        const uint8_t *d = reply + 28 + 12 * i;
        CHECK(get64(d) == (i == 0 ? T_TOKEN_A : T_TOKEN_B));
        CHECK(d[10] == MACH_MSG_TYPE_MOVE_SEND && d[11] == 0 /* PORT */);
    }
    CHECK(parse(reply, size, &env, &rd) == XW_OK);
    CHECK(env.ndescs == (uint32_t)n_ids);
    CHECK(xw_reader_root(&rd, &root) == XW_OK);

    CHECK(xw_dict_find(&rd, "return-value", &rv) == XW_OK);
    CHECK(vstr(&rv, "bsx_class") && !strcmp(vstr(&rv, "bsx_class"), "RBSProcessHandle"));
    CHECK(xw_dict_find_v(&rv, "_pid", &v) == XW_OK && xw_as_uint64(&v, &u) == XW_OK && u == pid);
    CHECK(xw_dict_find_v(&rv, "_data", &v) == XW_OK && xw_as_uint64(&v, &u) == XW_OK && u == 0);
    CHECK(xw_dict_find_v(&rv, "&", &v) != XW_OK); /* no cached-handle reference */
    CHECK(xw_dict_find_v(&rv, "_identity", &ident) == XW_OK);
    CHECK(vstr(&ident, "bsx_class") && !strcmp(vstr(&ident, "bsx_class"), "RBSExtensionProcessIdentity"));
    CHECK(xw_dict_find_v(&ident, "_extensionIdentity", &v) == XW_OK &&
          xw_as_data(&v, &data, &dlen, &dd) == XW_OK);
    if (blob_id) CHECK(data && dlen > strlen(blob_id) && !memcmp(data + 2, blob_id, strlen(blob_id)));
    {
        xw_value hi, hp;
        CHECK(xw_dict_find_v(&ident, "_hostIdentifier", &hi) == XW_OK);
        CHECK(xw_dict_find_v(&hi, "_pid", &hp) == XW_OK && xw_as_int64(&hp, &i64) == XW_OK &&
              i64 == T_HOST_PID);
    }

    CHECK(xw_dict_find(&rd, "assertion-identifier", &ai) == XW_OK);
    CHECK(vstr(&ai, "bsx_class") && !strcmp(vstr(&ai, "bsx_class"), "RBSAssertionIdentifier"));
    CHECK(xw_dict_find_v(&ai, "count", &v) == XW_OK && xw_as_int64(&v, &i64) == XW_OK &&
          i64 == (int64_t)assertion);
    CHECK(xw_dict_find_v(&ai, "serverPid", &v) == XW_OK && xw_as_int64(&v, &i64) == XW_OK &&
          i64 == T_SELF_PID);
    CHECK(xw_dict_find_v(&ai, "clientPid", &v) == XW_OK);

    if (n_ids == 0) {
        CHECK(xw_dict_find(&rd, "managed-endpoint-by-launch-identifier", &eps) != XW_OK);
        return;
    }
    CHECK(xw_dict_find(&rd, "managed-endpoint-by-launch-identifier", &eps) == XW_OK);
    for (int i = 0; i < n_ids; i++) {
        CHECK(xw_dict_find_v(&eps, ids[i], &ep) == XW_OK);
        CHECK(vstr(&ep, "bsx_class") && !strcmp(vstr(&ep, "bsx_class"), "RBSMachEndpoint"));
        CHECK(vstr(&ep, "name") && !strcmp(vstr(&ep, "name"), ids[i]));
        CHECK(xw_dict_find_v(&ep, "nonLaunching", &v) == XW_OK && xw_as_bool(&v, &bval) == XW_OK &&
              bval == 0);
        CHECK(xw_dict_find_v(&ep, "port", &v) == XW_OK && xw_as_mach_send(&v, &desc) == XW_OK &&
              desc == (uint32_t)i);
    }
}

static void test_launch(void) {
    uint8_t body[4096], reply[2048];
    uint32_t n, size = 0;
    int base_assertions;
    static const char *const wc_ids[] = { "com.apple.WebKit.WebContent.launch" };
    static const char *const net_ids[] = { "com.apple.WebKit.Networking.launch", "bootstrap" };
    launch_vec lv;

    /* The vector the 23G90 client sends for WebContent. */
    memset(&lv, 0, sizeof(lv));
    lv.with_identity = 1;
    lv.identity_blob_id = "com.apple.WebKit.WebContent";
    lv.n_ids = 1;
    lv.ids[0] = wc_ids[0];
    n = build_launch(body, sizeof(body), &lv);
    CHECK(n > 0);

    /* 4a. Switch off: the old nil response, hook never called. */
    memset(&g_hook, 0, sizeof(g_hook));
    g_hook.next_pid = 9001;
    fakerb_set_spawn_hook(test_hook, &g_hook);
    lsd_webkit_helper_set_override(0);
    base_assertions = fakerb_assertion_count();
    CHECK(deliver(svchost_process_msg, g_rb_port, T_MSGH_WANTS_REPLY, body, n, reply,
                  1024, &size) == 1);
    expect_nil(reply, size);
    CHECK(g_hook.calls == 0 && fakerb_launched_count() == 0);

    /* 4b. Switch on, no hook: nil response. */
    lsd_webkit_helper_set_override(1);
    fakerb_set_spawn_hook(NULL, &g_hook);
    CHECK(deliver(svchost_process_msg, g_rb_port, T_MSGH_WANTS_REPLY, body, n, reply,
                  1024, &size) == 1);
    expect_nil(reply, size);
    CHECK(fakerb_launched_count() == 0);

    /* 4c. Failing hook and a hook that omits an endpoint: nil response,
     * no assertion recorded. */
    fakerb_set_spawn_hook(test_hook, &g_hook);
    g_hook.fail = 1;
    CHECK(deliver(svchost_process_msg, g_rb_port, T_MSGH_WANTS_REPLY, body, n, reply,
                  1024, &size) == 1);
    expect_nil(reply, size);
    CHECK(g_hook.calls == 1 && fakerb_launched_count() == 0);
    g_hook.fail = 0;
    g_hook.zero_endpoint = 1;
    CHECK(deliver(svchost_process_msg, g_rb_port, T_MSGH_WANTS_REPLY, body, n, reply,
                  1024, &size) == 1);
    expect_nil(reply, size);
    CHECK(g_hook.calls == 2 && fakerb_launched_count() == 0);
    CHECK(fakerb_assertion_count() == base_assertions);
    g_hook.zero_endpoint = 0;

    /* 3a. Live svchost path, WebContent identified from the identity blob. */
    CHECK(deliver(svchost_process_msg, g_rb_port, T_MSGH_WANTS_REPLY, body, n, reply,
                  1024, &size) == 1);
    CHECK(g_hook.calls == 3);
    CHECK(g_hook.ctx_seen == &g_hook);
    CHECK(!strcmp(g_hook.bundle_id, "com.apple.WebKit.WebContent"));
    CHECK(!strcmp(g_hook.extension_point, "com.apple.web-browser-engine.content"));
    CHECK(g_hook.n_ids == 1 && !strcmp(g_hook.ids[0], wc_ids[0]));
    CHECK(g_hook.host_pid == T_HOST_PID);
    CHECK(g_hook.env_jit_off == 3);
    CHECK(fakerb_launched_count() == 1 && fakerb_launched_pid(0) == 9002);
    CHECK(fakerb_assertion_count() == base_assertions + 1);
    CHECK(fakerb_assertion_valid(fakerb_launched_assertion(0)));
    check_launch_reply(reply, size, 9002, fakerb_launched_assertion(0), 1, wc_ids,
                       "com.apple.WebKit.WebContent");
    CHECK(size <= 1024);

    /* 3b. fakerb_process_msg kobject entry, Networking named by
     * _bundleIdentifier, two launch identifiers -> two descriptors. */
    memset(&lv, 0, sizeof(lv));
    lv.with_identity = 1;
    lv.bundle_identifier = "com.apple.WebKit.Networking";
    lv.n_ids = 2;
    lv.ids[0] = net_ids[0];
    lv.ids[1] = net_ids[1];
    n = build_launch(body, sizeof(body), &lv);
    uint32_t seq_before = g_hook.launch_seq;
    CHECK(deliver(fakerb_process_msg, g_rb_port, T_MSGH_WANTS_REPLY, body, n, reply,
                  sizeof(reply), &size) == 1);
    CHECK(!strcmp(g_hook.bundle_id, "com.apple.WebKit.Networking"));
    CHECK(g_hook.launch_seq == seq_before + 1);
    CHECK(fakerb_launched_count() == 2);
    check_launch_reply(reply, size, 9003, fakerb_launched_assertion(1), 2, net_ids, NULL);
    CHECK(fakerb_launched_assertion(1) != fakerb_launched_assertion(0));

    /* 3c. GPU without managed endpoints: simple reply, no endpoint dict. */
    memset(&lv, 0, sizeof(lv));
    lv.with_identity = 1;
    lv.bundle_identifier = "com.apple.WebKit.GPU";
    n = build_launch(body, sizeof(body), &lv);
    CHECK(deliver(svchost_process_msg, g_rb_port, T_MSGH_WANTS_REPLY, body, n, reply,
                  1024, &size) == 1);
    {
        xw_envelope env;
        xw_reader rd;
        xw_value rv;
        CHECK(parse(reply, size, &env, &rd) == XW_OK && env.ndescs == 0);
        CHECK(xw_dict_find(&rd, "return-value", &rv) == XW_OK);
        CHECK(xw_dict_find(&rd, "managed-endpoint-by-launch-identifier", &rv) != XW_OK);
    }
    CHECK(fakerb_launched_count() == 3);

    /* 4d. Refusals: hook never called, nil response. */
    int calls = g_hook.calls;
    memset(&lv, 0, sizeof(lv));
    lv.with_identity = 1;
    lv.bundle_identifier = "com.example.Widget";
    lv.identity_blob_id = "com.example.Widget";
    n = build_launch(body, sizeof(body), &lv);
    CHECK(deliver(svchost_process_msg, g_rb_port, T_MSGH_WANTS_REPLY, body, n, reply, 1024, &size) == 1);
    expect_dead_reply(reply, size);
    CHECK(deliver(fakerb_process_msg, g_rb_port, T_MSGH_WANTS_REPLY, body, n, reply, 1024, &size) == 1);
    expect_dead_reply(reply, size);
    /* Same with the WebKit helper switched off (the ShareSheet UI scene). */
    lsd_webkit_helper_set_override(0);
    lv.bundle_identifier = "com.apple.sharing.ShareSheetUI";
    lv.identity_blob_id = "com.apple.sharing.ShareSheetUI";
    n = build_launch(body, sizeof(body), &lv);
    CHECK(deliver(svchost_process_msg, g_rb_port, T_MSGH_WANTS_REPLY, body, n, reply, 1024, &size) == 1);
    expect_dead_reply(reply, size);
    lsd_webkit_helper_set_override(1);

    memset(&lv, 0, sizeof(lv));
    lv.bundle_identifier = "com.apple.WebKit.WebContent"; /* no _identity */
    n = build_launch(body, sizeof(body), &lv);
    CHECK(deliver(svchost_process_msg, g_rb_port, T_MSGH_WANTS_REPLY, body, n, reply, 1024, &size) == 1);
    expect_nil(reply, size);

    memset(&lv, 0, sizeof(lv));
    lv.with_identity = 1;
    lv.bundle_identifier = "com.apple.WebKit.WebContent";
    lv.request_class = "RBSTerminateRequest";
    n = build_launch(body, sizeof(body), &lv);
    CHECK(deliver(svchost_process_msg, g_rb_port, T_MSGH_WANTS_REPLY, body, n, reply, 1024, &size) == 1);
    expect_nil(reply, size);

    memset(&lv, 0, sizeof(lv));
    lv.with_identity = 1;
    lv.bundle_identifier = "com.apple.WebKit.WebContent";
    lv.n_ids = 5;
    for (int i = 0; i < 5; i++) lv.ids[i] = "id";
    n = build_launch(body, sizeof(body), &lv);
    CHECK(deliver(svchost_process_msg, g_rb_port, T_MSGH_WANTS_REPLY, body, n, reply, 1024, &size) == 1);
    expect_nil(reply, size);

    /* Identity too large to echo inside the 1000-byte svchost body:
     * the dry run refuses before anything is spawned. */
    memset(&lv, 0, sizeof(lv));
    lv.with_identity = 1;
    lv.identity_blob_id = "com.apple.WebKit.WebContent";
    lv.identity_pad = 950;
    lv.n_ids = 1;
    lv.ids[0] = wc_ids[0];
    n = build_launch(body, sizeof(body), &lv);
    CHECK(n > 0);
    CHECK(deliver(svchost_process_msg, g_rb_port, T_MSGH_WANTS_REPLY, body, n, reply, 1024, &size) == 1);
    expect_nil(reply, size);

    /* Missing argument entirely. */
    {
        xw_builder b;
        CHECK_RC(xw_builder_init(&b, body, sizeof(body)));
        CHECK_RC(xw_dict_begin(&b));
        CHECK_RC(xw_dict_add_string(&b, FAKERB_RBS_KEY_SELECTOR, FAKERB_RBS_SEL_EXECUTE_LAUNCH));
        CHECK_RC(xw_dict_end(&b));
        CHECK(deliver(svchost_process_msg, g_rb_port, T_MSGH_WANTS_REPLY, body, xw_builder_len(&b),
                      reply, 1024, &size) == 1);
        expect_nil(reply, size);
    }
    CHECK(g_hook.calls == calls && fakerb_launched_count() == 3);

    /* One-way delivery (msgh_id 0x10000000) on the kobject entry: no reply. */
    lsd_webkit_helper_set_override(0);
    memset(&lv, 0, sizeof(lv));
    lv.with_identity = 1;
    lv.bundle_identifier = "com.apple.WebKit.WebContent";
    n = build_launch(body, sizeof(body), &lv);
    CHECK(deliver(fakerb_process_msg, g_rb_port, T_MSGH_ONE_WAY, body, n, reply, sizeof(reply), &size) == 1);
    CHECK(size == 0);

    /* The existing native handshake is unchanged. */
    {
        xw_builder b;
        xw_envelope env;
        xw_reader rd;
        xw_value rv, h;
        CHECK_RC(xw_builder_init(&b, body, sizeof(body)));
        CHECK_RC(xw_dict_begin(&b));
        CHECK_RC(xw_dict_add_string(&b, FAKERB_RBS_KEY_SELECTOR, FAKERB_MSG_HANDSHAKE));
        CHECK_RC(xw_dict_end(&b));
        CHECK(deliver(svchost_process_msg, g_rb_port, T_MSGH_WANTS_REPLY, body, xw_builder_len(&b),
                      reply, 1024, &size) == 1);
        CHECK(parse(reply, size, &env, &rd) == XW_OK && env.ndescs == 0);
        CHECK(xw_dict_find(&rd, "return-value", &rv) == XW_OK);
        CHECK(xw_dict_find_v(&rv, "_handle", &h) == XW_OK);
        CHECK(vstr(&rv, "bsx_class") && !strcmp(vstr(&rv, "bsx_class"), "RBSHandshakeResponse"));
    }
    fakerb_set_spawn_hook(NULL, NULL);
    lsd_webkit_helper_set_override(-1);
    printf("runningboard launch: done\n");
}

/* ------------------------------------------------------------------ */
/* 5. In-place descriptor insertion.                                   */
/* ------------------------------------------------------------------ */

static void test_finish_reply(void) {
    uint8_t buf[256];
    uint32_t out = 0;
    xw_desc d[2];
    memset(buf, 0, sizeof(buf));
    for (int i = 0; i < 40; i++) buf[24 + i] = (uint8_t)(i + 1);
    memset(d, 0, sizeof(d));
    d[0].dtype = XW_DESC_PORT; d[0].disposition = MACH_MSG_TYPE_MOVE_SEND; d[0].obj = T_TOKEN_A;
    d[1].dtype = XW_DESC_PORT; d[1].disposition = MACH_MSG_TYPE_COPY_SEND; d[1].obj = T_TOKEN_B;
    CHECK(xw_envelope_finish_reply(0x55, buf, sizeof(buf), 40, d, 2, &out) == XW_OK);
    CHECK(out == 24 + 4 + 24 + 40);
    CHECK(get32(buf) == (0x80000000u | 18u) && get32(buf + 4) == out && get32(buf + 8) == 0x55);
    CHECK(get32(buf + 24) == 2 && get64(buf + 28) == T_TOKEN_A && buf[38] == 17 && buf[39] == 0);
    CHECK(get64(buf + 40) == T_TOKEN_B && buf[50] == 19);
    int same = 1;
    for (int i = 0; i < 40; i++) same &= buf[52 + i] == (uint8_t)(i + 1);
    CHECK(same);
    CHECK(xw_envelope_finish_reply(0x55, buf, 24 + 40 + 10, 40, d, 2, &out) == XW_ERR_NOSPACE);
    d[1].dtype = XW_DESC_OOL;
    CHECK(xw_envelope_finish_reply(0x55, buf, sizeof(buf), 40, d, 2, &out) == XW_ERR_BAD_TYPE);
    memset(buf, 0, sizeof(buf));
    buf[24] = 0xab;
    CHECK(xw_envelope_finish_reply(0x66, buf, sizeof(buf), 1, NULL, 0, &out) == XW_OK);
    CHECK(out == 25 && get32(buf) == 18u && buf[24] == 0xab);
    printf("finish_reply: done\n");
}

int main(void) {
    if (svchost_init() != KERN_SUCCESS || fakerb_init() != KERN_SUCCESS) {
        printf("init failed\n");
        return 1;
    }
    fakerb_set_self_pid(T_SELF_PID);
    g_rb_port = svchost_lookup_port(FAKERB_SERVICE_NAME);
    CHECK(g_rb_port != MACH_PORT_NULL);
    test_registry();
    test_lsd();
    test_launch();
    test_finish_reply();
    printf("webkit_launch_test: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
