/* Native fixture for the Mach envelopes on either side of real libxpc. The
 * exec/spawn/attach/reap code is the same code used by the guest interposer. */
#define _GNU_SOURCE
#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <semaphore.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "ipc.h"
#include "lsk_env.h"
#include "webkit_relay_api.h"
#include "xpcwire.h"
#include "workq.h"

enum {
    CHECK_IN = 0x77303074u,
    BOOTSTRAP = 0x40000000u,
    EP_SETUP = 0x40000010u,
    EP_CONNECT = 0x40000011u,
    EP_PING = 0x40000012u,
    EP_WAIT = 0x40000013u,
    EP_ACK = 0x40000014u,
    LOG_STREAM_REQ = 0x40000015u,
    LOG_STREAM_CREATE = 3838u,
    SENTINEL_FD = 123,
    TEST_CS_OPS_STATUS = 0u,
    TEST_CS_OPS_CDHASH = 5u,
    TEST_CS_OPS_ENTITLEMENTS_BLOB = 7u,
    TEST_CS_OPS_DER_ENTITLEMENTS_BLOB = 16u
};
union message { mach_msg_header_t h; uint64_t align; uint8_t bytes[1024]; };
struct checkin { mach_msg_base_t base; mach_msg_port_descriptor_t moved, callback; };
_Static_assert(sizeof(struct checkin) == 52, "23G90 libxpc check-in");

static uint32_t get_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}
static void make_audit_token(uint32_t tok[8], uint32_t pid, uint32_t ver) {
    tok[0] = tok[1] = tok[2] = tok[3] = tok[4] = 501;
    tok[5] = pid;
    tok[6] = 0;
    tok[7] = ver;
}
static void assert_webkit_entitlements(int pid, const uint32_t tok[8]) {
    static const char key[] = "com.apple.private.webkit.use-xpc-endpoint";
    const size_t key_len = sizeof(key) - 1;
    int err = -1;

    /* CS_OPS_STATUS reports CS_VALID | CS_ADHOC (0x3). */
    uint32_t status = 0;
    assert(webkit_relay_csops(pid, TEST_CS_OPS_STATUS, &status, sizeof(status), tok, &err) == 1);
    assert(err == 0 && status == 0x3u);

    /* SecTask 2-step probe: 8-byte header probe -> ERANGE (34) + big-endian {magic, total}. */
    uint8_t probe[20];
    memset(probe, 0xaa, sizeof(probe));
    assert(webkit_relay_csops(pid, TEST_CS_OPS_DER_ENTITLEMENTS_BLOB, probe, 8, tok, &err) == 1);
    assert(err == 34 && get_be32(probe) == 0xfade7172u);
    uint32_t der_total = get_be32(probe + 4);
    assert(der_total == 63u);

    /* Partial buffer (> 8 and < total): ERANGE (34), only 8-byte header written. */
    memset(probe, 0x55, sizeof(probe));
    assert(webkit_relay_csops(pid, TEST_CS_OPS_DER_ENTITLEMENTS_BLOB, probe, sizeof(probe), tok, &err) == 1);
    assert(err == 34 && get_be32(probe) == 0xfade7172u && get_be32(probe + 4) == der_total);
    for (size_t i = 8; i < sizeof(probe); ++i) assert(probe[i] == 0x55);

    /* Exact-sized read + libxpc 0x408 stack-buffer read must return identical CoreEntitlements DER. */
    uint8_t exact[63], big[0x408];
    memset(exact, 0xaa, sizeof(exact));
    memset(big, 0xaa, sizeof(big));
    assert(webkit_relay_csops(pid, TEST_CS_OPS_DER_ENTITLEMENTS_BLOB, exact, sizeof(exact), tok, &err) == 1);
    assert(err == 0);
    assert(webkit_relay_csops(pid, TEST_CS_OPS_DER_ENTITLEMENTS_BLOB, big, sizeof(big), tok, &err) == 1);
    assert(err == 0 && memcmp(exact, big, sizeof(exact)) == 0);

    /* Validate every byte of CoreEntitlements v2 ASN.1 DER grammar (23G90 CEValidate). */
    assert(get_be32(exact) == 0xfade7172u && get_be32(exact + 4) == 63u);
    const uint8_t *d = exact + 8;
    assert(d[0] == 0x70 && d[1] == 53u);                  /* [APPLICATION 16] CONSTRUCTED */
    assert(d[2] == 0x02 && d[3] == 0x01 && d[4] == 0x01); /* INTEGER 1 */
    assert(d[5] == 0xb0 && d[6] == 48u);                  /* [CONTEXT 16] CONSTRUCTED */
    assert(d[7] == 0x30 && d[8] == 46u);                  /* SEQUENCE (single pair) */
    assert(d[9] == 0x0c && d[10] == key_len);             /* UTF8String key */
    assert(memcmp(d + 11, key, key_len) == 0);
    assert(d[11 + key_len] == 0x01 && d[12 + key_len] == 0x01 && d[13 + key_len] == 0xff); /* BOOLEAN true */

    /* XML plist blob (CS_OPS_ENTITLEMENTS_BLOB = 7): 2-step probe + content check. */
    assert(webkit_relay_csops(pid, TEST_CS_OPS_ENTITLEMENTS_BLOB, probe, 8, tok, &err) == 1);
    assert(err == 34 && get_be32(probe) == 0xfade7171u);
    uint32_t xml_total = get_be32(probe + 4);
    assert(xml_total > 8u && xml_total < sizeof(big));
    memset(big, 0, sizeof(big));
    assert(webkit_relay_csops(pid, TEST_CS_OPS_ENTITLEMENTS_BLOB, big, xml_total, tok, &err) == 1);
    assert(err == 0 && get_be32(big) == 0xfade7171u && get_be32(big + 4) == xml_total);
    big[xml_total] = '\0';
    assert(strstr((const char *)(big + 8), "<key>com.apple.private.webkit.use-xpc-endpoint</key>\n<true/>") != NULL);
}
static void assert_no_webkit_entitlements(int pid, const uint32_t tok[8]) {
    int err = -1;
    uint32_t status = 0xdeadbeefu;
    assert(webkit_relay_csops(pid, TEST_CS_OPS_STATUS, &status, sizeof(status), tok, &err) == 1);
    assert(err == 0 && status == 0u);

    uint8_t buf[0x408];
    memset(buf, 0xaa, sizeof(buf));
    assert(webkit_relay_csops(pid, TEST_CS_OPS_DER_ENTITLEMENTS_BLOB, buf, 8, tok, &err) == 1);
    assert(err == 0 && get_be32(buf) == 0u && get_be32(buf + 4) == 0u);

    memset(buf, 0xaa, sizeof(buf));
    assert(webkit_relay_csops(pid, TEST_CS_OPS_DER_ENTITLEMENTS_BLOB, buf, sizeof(buf), tok, &err) == 1);
    assert(err == 0 && get_be32(buf) == 0u && get_be32(buf + 4) == 0u);

    memset(buf, 0xaa, sizeof(buf));
    assert(webkit_relay_csops(pid, TEST_CS_OPS_ENTITLEMENTS_BLOB, buf, sizeof(buf), tok, &err) == 1);
    assert(err == 0 && get_be32(buf) == 0u && get_be32(buf + 4) == 0u);
}
static void assert_csops_malformed_controls(int valid_pid) {
    int err = -1;
    uint8_t small[8];
    uint32_t good_tok[8], bad_pid_tok[8], bad_ver0_tok[8], bad_ver2_tok[8];
    make_audit_token(good_tok, (uint32_t)valid_pid, 1);
    make_audit_token(bad_pid_tok, (uint32_t)valid_pid + 1u, 1);
    make_audit_token(bad_ver0_tok, (uint32_t)valid_pid, 0);
    make_audit_token(bad_ver2_tok, (uint32_t)valid_pid, 2);

    /* Unhandled op returns 0 so bsd.c keeps fallback handling. */
    assert(webkit_relay_csops(valid_pid, TEST_CS_OPS_CDHASH, small, sizeof(small), good_tok, &err) == 0);

    /* NULL useraddr or negative pid -> EINVAL (22). */
    assert(webkit_relay_csops(valid_pid, TEST_CS_OPS_DER_ENTITLEMENTS_BLOB, NULL, 64, good_tok, &err) == 1 && err == 22);
    assert(webkit_relay_csops(valid_pid, TEST_CS_OPS_ENTITLEMENTS_BLOB, NULL, 64, good_tok, &err) == 1 && err == 22);
    assert(webkit_relay_csops(valid_pid, TEST_CS_OPS_STATUS, NULL, 4, good_tok, &err) == 1 && err == 22);
    assert(webkit_relay_csops(-1, TEST_CS_OPS_DER_ENTITLEMENTS_BLOB, small, sizeof(small), NULL, &err) == 1 && err == 22);

    /* Too-small buffer sizes -> ERANGE (34) without touching buffer bytes. */
    memset(small, 0x77, sizeof(small));
    assert(webkit_relay_csops(valid_pid, TEST_CS_OPS_STATUS, small, 0, good_tok, &err) == 1 && err == 34);
    assert(webkit_relay_csops(valid_pid, TEST_CS_OPS_STATUS, small, 3, good_tok, &err) == 1 && err == 34);
    assert(webkit_relay_csops(valid_pid, TEST_CS_OPS_DER_ENTITLEMENTS_BLOB, small, 0, good_tok, &err) == 1 && err == 34);
    assert(webkit_relay_csops(valid_pid, TEST_CS_OPS_DER_ENTITLEMENTS_BLOB, small, 4, good_tok, &err) == 1 && err == 34);
    assert(webkit_relay_csops(valid_pid, TEST_CS_OPS_DER_ENTITLEMENTS_BLOB, small, 7, good_tok, &err) == 1 && err == 34);
    assert(webkit_relay_csops(valid_pid, TEST_CS_OPS_ENTITLEMENTS_BLOB, small, 7, good_tok, &err) == 1 && err == 34);
    for (size_t i = 0; i < sizeof(small); ++i) assert(small[i] == 0x77);

    /* Mismatched audit_token pid or wrong pidversion -> ESRCH (3), even for an authorized peer. */
    uint8_t buf[128];
    memset(buf, 0x66, sizeof(buf));
    assert(webkit_relay_csops(valid_pid, TEST_CS_OPS_DER_ENTITLEMENTS_BLOB, buf, sizeof(buf), bad_pid_tok, &err) == 1 && err == 3);
    assert(webkit_relay_csops(valid_pid, TEST_CS_OPS_DER_ENTITLEMENTS_BLOB, buf, sizeof(buf), bad_ver0_tok, &err) == 1 && err == 3);
    assert(webkit_relay_csops(valid_pid, TEST_CS_OPS_DER_ENTITLEMENTS_BLOB, buf, sizeof(buf), bad_ver2_tok, &err) == 1 && err == 3);
    assert(webkit_relay_csops(0, TEST_CS_OPS_DER_ENTITLEMENTS_BLOB, buf, sizeof(buf), good_tok, &err) == 1 && err == 3);
    for (size_t i = 0; i < sizeof(buf); ++i) assert(buf[i] == 0x66);
}

/* Only the worker is substituted: the real relay enqueues the reply on its
 * guarded receiver, and kevent.c hands this worker the actual notification. */
static sem_t worker_ready;
static struct kevent_qos_s delivered;
int workq_dispatch_kevent(uint64_t wlh, const struct kevent_qos_s *event, int count, int qos) {
    (void)qos;
    assert(wlh == DISPATCH_WLH_ANON && count == 1 && event->filter == EVFILT_MACHPORT);
    delivered = *event;
    assert(!sem_post(&worker_ready));
    return 1;
}
void workq_lock(void) {} void workq_unlock(void) {}
int workq_is_wlh_busy(uint64_t wlh) { (void)wlh; return 0; }
int workq_set_wlh_busy(uint64_t wlh, int busy) { (void)wlh; (void)busy; return 1; }
uint32_t _mach_thread_self(void) { return 0x303; }
void set_errno(int value) { errno = value; }

static void await_reply_note(const struct kevent_qos_s *change) {
    struct timespec deadline;
    assert(!clock_gettime(CLOCK_REALTIME, &deadline)); deadline.tv_sec += 5;
    int rc;
    do { rc = sem_timedwait(&worker_ready, &deadline); } while (rc && errno == EINTR);
    assert(!rc && delivered.ident == change->ident && delivered.udata == change->udata);
}

static void reply_change(struct kevent_qos_s *change, uint16_t flags, int expected_errno) {
    struct kevent_qos_s receipt = {0};
    change->flags = flags;
    int n = kevent_apply_changes(DISPATCH_WLH_ANON, change, 1, &receipt, 1, KEVENT_FLAG_ERROR_EVENTS);
    assert(n == !!expected_errno);
    if (n) assert(receipt.flags == (flags | EV_ERROR) && receipt.data == expected_errno);
}

/* Force the exited-before-parent-attach ordering without sleeps. Only the
 * early-exit fixture is live at this point; let the production POLL reap it. */
static int exit_before_attach;
static siginfo_t early_exit;
extern kern_return_t __real_ipc_relay_parent(int fd, mach_port_t *port);
kern_return_t __wrap_ipc_relay_parent(int fd, mach_port_t *port) {
    if (exit_before_attach) {
        assert(!waitid(P_ALL, 0, &early_exit, WEXITED | WNOWAIT));
        assert(early_exit.si_code == CLD_EXITED && early_exit.si_status == 7);
    }
    return __real_ipc_relay_parent(fd, port);
}

static int ctl(unsigned op, uint32_t token, uint32_t port, struct webkit_relay_result *result) {
    struct webkit_relay_request req = {op, token, port};
    size_t size = sizeof(*result);
    return webkit_relay_control(result, &size, &req, sizeof(req));
}
static mach_port_t receive_port(void) {
    mach_port_t p;
    assert(!ipc_port_allocate(ipc_task_self(), MACH_PORT_RIGHT_RECEIVE, &p));
    return p;
}
static void destroy(mach_port_t p) { assert(!ipc_port_destroy(ipc_task_self(), p)); }
static void send_message(mach_msg_header_t *msg) {
    int rc = ipc_msg(msg, MACH_SEND_MSG | MACH_SEND_TIMEOUT, msg->msgh_size, 0, 0, 5000, 0, NULL, 0);
    if (rc) fprintf(stderr, "send id=%x dest=%x bits=%x: %x\n", msg->msgh_id, msg->msgh_remote_port, msg->msgh_bits, rc);
    assert(!rc);
}
static union message receive_with_audit(mach_port_t port, unsigned id, unsigned expected_sender, uint32_t out_tok[8]) {
    union message m = {0};
    assert(!ipc_msg(&m, MACH_RCV_MSG | MACH_RCV_TIMEOUT | (3u << 24), 0, sizeof(m), port, 5000, 0, NULL, 0));
    assert(m.h.msgh_id == id);
    uint8_t *trailer = m.bytes + ((m.h.msgh_size + 3u) & ~3u);
    uint32_t tok[8];
    memcpy(tok, trailer + 20, sizeof(tok));
    if (expected_sender != UINT32_MAX) assert(tok[5] == expected_sender);
    if (out_tok) memcpy(out_tok, tok, sizeof(tok));
    return m;
}
static union message receive(mach_port_t port, unsigned id, unsigned sender) {
    return receive_with_audit(port, id, sender, NULL);
}
static void send_port_msg(mach_port_t dest, mach_port_t reply, unsigned id, mach_port_t port, unsigned disp) {
    struct { mach_msg_base_t base; mach_msg_port_descriptor_t desc; } msg = {
        .base = {
            .header = {
                .msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, reply ? MACH_MSG_TYPE_MAKE_SEND_ONCE : 0) |
                             (port ? MACH_MSGH_BITS_COMPLEX : 0),
                .msgh_size = port ? sizeof(msg) : sizeof(mach_msg_header_t),
                .msgh_remote_port = dest,
                .msgh_local_port = reply,
                .msgh_id = id
            },
            .body = { port ? 1u : 0u }
        },
        .desc = { .name = port, .disposition = (uint8_t)disp, .type = MACH_MSG_PORT_DESCRIPTOR }
    };
    send_message(&msg.base.header);
}
static void send_reply_port(mach_port_t reply_once, unsigned id, mach_port_t port, unsigned disp) {
    struct { mach_msg_base_t base; mach_msg_port_descriptor_t desc; } msg = {
        .base = {
            .header = {
                .msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0) | (port ? MACH_MSGH_BITS_COMPLEX : 0),
                .msgh_size = port ? sizeof(msg) : sizeof(mach_msg_header_t),
                .msgh_remote_port = reply_once,
                .msgh_id = id
            },
            .body = { port ? 1u : 0u }
        },
        .desc = { .name = port, .disposition = (uint8_t)disp, .type = MACH_MSG_PORT_DESCRIPTOR }
    };
    send_message(&msg.base.header);
}
static mach_port_t msg_port0(const union message *m) {
    mach_msg_port_descriptor_t d;
    assert((m->h.msgh_bits & MACH_MSGH_BITS_COMPLEX) && m->h.msgh_size >= sizeof(mach_msg_base_t) + sizeof(d));
    memcpy(&d, m->bytes + sizeof(mach_msg_base_t), sizeof(d));
    assert(d.type == MACH_MSG_PORT_DESCRIPTOR && d.name);
    return d.name;
}
static void send_dict(mach_port_t dest, mach_port_t reply, const char *name, mach_port_t server, unsigned disposition) {
    uint8_t body[512];
    xw_builder b;
    assert(!xw_builder_init(&b, body, sizeof(body)) && !xw_dict_begin(&b));
    assert(!xw_dict_add_string(&b, "message-name", name));
    if (server) assert(!xw_dict_add_mach_send(&b, "server-port", server, disposition));
    assert(!xw_dict_end(&b));
    union message m;
    uint32_t size;
    assert(!xw_envelope_build_reply(&(xw_envelope){.local=dest}, m.bytes, sizeof(m), body,
                                    xw_builder_len(&b), b.descs, b.ndescs, &size));
    if (reply) {
        m.h.msgh_id = BOOTSTRAP;
        m.h.msgh_bits = MACH_MSGH_BITS_COMPLEX | MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE);
        m.h.msgh_local_port = reply;
    }
    send_message(&m.h);
}
static mach_port_t check_dict(const union message *m, const char *name) {
    xw_envelope env;
    xw_reader r;
    xw_value value;
    const char *s;
    uint32_t n, index;
    assert(!xw_envelope_parse(m, m->h.msgh_size, &env) && env.ndescs <= 1);
    assert(!xw_reader_init(&r, env.payload, env.payload_len, env.descs, env.ndescs));
    assert(!xw_dict_find(&r,"message-name",&value) && !xw_as_string(&value,&s,&n));
    assert(n == strlen(name) + 1 && !memcmp(s, name, n));
    const char *traced = webkit_relay_message_name(m, m->h.msgh_size, 0);
    assert(traced && !strcmp(traced, name));
    if (!env.ndescs) return MACH_PORT_NULL;
    assert(!xw_dict_find(&r,"server-port",&value) && !xw_as_mach_send(&value,&index) && index == 0);
    assert(env.descs[0].disposition == MACH_MSG_TYPE_PORT_SEND);
    return (mach_port_t)env.descs[0].obj;
}
static unsigned fd_count(void) {
    DIR *d = opendir("/proc/self/fd");
    assert(d);
    unsigned n = 0;
    while (readdir(d)) ++n;
    closedir(d);
    return n;
}

/* Called in the exec'd helper after WK_ATTACH. Use actual 23G90 frame IDs
 * and layout, including an imported OOL body following two port rights. */
static void check_coreipc_trace(void) {
    uint8_t body[16] = {0, 0, 0x45, 0x0f}; /* 3909: InitializeWebProcess */
    union message m = {0};
    m.h.msgh_id = 0x0dba0dba;
    m.h.msgh_size = sizeof(m.h) + sizeof(body);
    memcpy(m.bytes + sizeof(m.h), body, sizeof(body));
    const char *name = webkit_relay_message_name(&m, m.h.msgh_size, 0);
    assert(name && !strcmp(name, "WebProcess_InitializeWebProcess"));
    assert(!setenv("IOSWINE_WEBKIT_REPLY_TRACE", "10", 1));
    assert(!webkit_relay_message_name(&m, m.h.msgh_size, 0));
    assert(!setenv("IOSWINE_WEBKIT_REPLY_TRACE", "1", 1));

    mach_msg_base_t base = {.header = m.h, .body = {2}};
    base.header.msgh_bits |= MACH_MSGH_BITS_COMPLEX;
    size_t off = sizeof(base) + 2 * sizeof(mach_msg_port_descriptor_t);
    base.header.msgh_size = off + sizeof(body);
    memset(&m, 0, sizeof(m)); /* port descriptor type is zero */
    memcpy(&m, &base, sizeof(base));
    body[2] = 0xff; body[3] = 0x0e; /* 3839: CreateLogStreamReply */
    memcpy(m.bytes + off, body, sizeof(body));
    name = webkit_relay_message_name(&m, m.h.msgh_size, 0);
    assert(name && !strcmp(name, "WebProcessProxy_CreateLogStreamReply"));
    body[2] = 0x39; body[3] = 0x30; /* 12345: not in the table */
    memcpy(m.bytes + off, body, sizeof(body));
    name = webkit_relay_message_name(&m, m.h.msgh_size, 0);
    assert(name && !strcmp(name, "CoreIPC#12345"));
    body[2] = 0xff; body[3] = 0x0e;
    memcpy(m.bytes + off, body, sizeof(body));
    ++base.body.msgh_descriptor_count;
    base.header.msgh_id = 0x0dba1dba;
    mach_msg_ool_descriptor_t ool = {.address = (uintptr_t)body, .size = sizeof(body), .type = MACH_MSG_OOL_DESCRIPTOR};
    base.header.msgh_size = off + sizeof(ool);
    memcpy(&m, &base, sizeof(base));
    memcpy(m.bytes + off, &ool, sizeof(ool));
    name = webkit_relay_message_name(&m, m.h.msgh_size, 0);
    assert(name && !strcmp(name, "WebProcessProxy_CreateLogStreamReply"));
    --m.h.msgh_size;
    assert(!webkit_relay_message_name(&m, m.h.msgh_size, 0)); /* truncated OOL */
    base.body.msgh_descriptor_count = UINT32_MAX;
    memcpy(&m, &base, sizeof(base));
    assert(!webkit_relay_message_name(&m, m.h.msgh_size, 0));
}

extern long webkit_relay_test_uid;

static void helper(const char *role) {
    assert(!strcmp(role, "WebContent") || !strcmp(role, "Networking"));
    const char *wk_role = getenv("IOSWINE_WEBKIT_ROLE"), *trust = getenv("IOSWINE_TRUST_SOCK");
    if (!strcmp(role, "WebContent")) assert(wk_role && !strcmp(wk_role, "content") && !trust);
    else assert(wk_role && !strcmp(wk_role, "network") && !trust); /* no proxy running here */
    assert(prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0) == 1);
    /* Same-UID fork/exec: a helper keeps the UI process's non-root identity. */
    char parent_proc[32];
    struct stat parent_st;
    snprintf(parent_proc, sizeof(parent_proc), "/proc/%d", (int)getppid());
    assert(!stat(parent_proc, &parent_st) && parent_st.st_uid == getuid());
    assert(getuid() && geteuid() == getuid() && getgid() == getegid());
    assert(!strcmp(getenv("JavaScriptCoreUseJIT"),"0") && !strcmp(getenv("JSC_useJIT"),"0"));
    assert(!strcmp(getenv("GIGACAGE_ENABLED"),"0") && !strcmp(getenv("IOSWINE_WEBKIT_CHILD_FD"),"3"));
    assert(!getenv("IOSWINE_WEBKIT_HELPER") && !getenv("IOSWINE_LOADER"));
    assert(!strcmp(getenv("IOSWINE_SYSROOT"),"/fixture/sysroot") &&
           !strcmp(getenv("IOSWINE_DSC"),"/fixture/dyld_shared_cache_arm64e") &&
           fcntl(SENTINEL_FD, F_GETFD) < 0 && errno == EBADF);
    int sig;
    assert(!prctl(PR_GET_PDEATHSIG, &sig) && sig == SIGKILL);
    mach_port_t listener = receive_port();
    assert(!ipc_port_insert_right(ipc_task_self(), listener, listener, MACH_MSG_TYPE_MAKE_SEND));
    assert(!ctl(WK_ATTACH, 0, listener, &(struct webkit_relay_result){0}));
    check_coreipc_trace(); /* also proves the parent's opt-in survived exec */
    pid_t parent = getppid();
    uint32_t parent_tok[8], self_tok[8], pid1_tok[8];
    make_audit_token(self_tok, (uint32_t)getpid(), 1);
    make_audit_token(pid1_tok, 1, 1);
    union message m = receive_with_audit(listener, CHECK_IN, (unsigned)parent, parent_tok);
    struct checkin in;
    memcpy(&in, m.bytes, sizeof(in));
    assert(in.base.body.msgh_descriptor_count == 2 && in.moved.disposition == MACH_MSG_TYPE_PORT_RECEIVE);
    assert(in.callback.disposition == MACH_MSG_TYPE_PORT_SEND);
    /* After w00t check-in, UIProcess is an authorized relay peer; self and unrelated PIDs are denied. */
    assert_webkit_entitlements((int)parent, parent_tok);
    assert_no_webkit_entitlements(0, NULL);
    assert_no_webkit_entitlements((int)getpid(), self_tok);
    assert_no_webkit_entitlements(1, pid1_tok);
    assert_csops_malformed_controls((int)parent);
    mach_port_limits_t limits;
    uint32_t count = 1;
    assert(!ipc_port_get_attributes(ipc_task_self(), in.moved.name, MACH_PORT_LIMITS_INFO, &limits, &count) && limits.mpl_qlimit == 17);
    m = receive(in.moved.name, BOOTSTRAP, parent);
    mach_port_t server = check_dict(&m, "bootstrap");
    assert(server);
    /* WebContent returns only the real reply's message-name. Networking
     * includes an extra right to check identity on the round trip. */
    if (!strcmp(role, "WebContent")) {
        assert(!ipc_port_deallocate(ipc_task_self(), server));
        server = MACH_PORT_NULL;
    }
    send_dict(m.h.msgh_remote_port, 0, "process-finished-launching", server, MACH_MSG_TYPE_MOVE_SEND);

    /* Wait for optional 3-process XPCEndpoint test command from UIProcess. */
    for (;;) {
        union message cmd = {0};
        int rc = ipc_msg(&cmd, MACH_RCV_MSG | (3u << 24), 0, sizeof(cmd), in.moved.name, 0, 0, NULL, 0);
        if (rc) break;
        if (cmd.h.msgh_id == EP_SETUP && !strcmp(role, "Networking")) {
            /* Networking creates an anonymous XPCEndpoint listener and sends it to UIProcess. */
            mach_port_t ep = receive_port();
            send_reply_port(cmd.h.msgh_remote_port, EP_ACK, ep, MACH_MSG_TYPE_MAKE_SEND);
            /* Accept direct w00t check-in from WebContent via the delegated endpoint. */
            uint32_t peer_tok[8];
            union message ep_in = receive_with_audit(ep, CHECK_IN, UINT32_MAX, peer_tok);
            uint32_t peer_pid = peer_tok[5];
            assert(peer_pid != (uint32_t)parent && peer_pid != (uint32_t)getpid() && peer_tok[7] == 1u);
            struct checkin ep_chk;
            memcpy(&ep_chk, ep_in.bytes, sizeof(ep_chk));
            assert(ep_chk.base.body.msgh_descriptor_count == 2 &&
                   ep_chk.moved.disposition == MACH_MSG_TYPE_PORT_RECEIVE &&
                   ep_chk.callback.disposition == MACH_MSG_TYPE_PORT_SEND);
            /* Server-side WebKit::XPCEndpoint check: WebContent peer must be entitled. */
            assert_webkit_entitlements((int)peer_pid, peer_tok);
            assert_no_webkit_entitlements((int)getpid(), self_tok);
            assert_no_webkit_entitlements(1, pid1_tok);
            mach_port_t no_senders = receive_port();
            assert(!ipc_port_request_notification(ipc_task_self(), ep_chk.moved.name, MACH_NOTIFY_NO_SENDERS, 0,
                                                  no_senders, MACH_MSG_TYPE_MAKE_SEND_ONCE, NULL));
            /* Push a message to WebContent's callback port so XPCEndpointClient verifies Networking. */
            send_port_msg(ep_chk.callback.name, 0, EP_PING, 0, 0);
            /* Wait until WebContent tears down its endpoint channel (closes its send right). */
            (void)receive(no_senders, MACH_NOTIFY_NO_SENDERS, 0);
            /* Once WebContent's per-peer ingress slot is closed, its PID is revoked even while ep stays open. */
            assert_no_webkit_entitlements((int)peer_pid, peer_tok);
            /* UIProcess remains an active peer. */
            assert_webkit_entitlements((int)parent, parent_tok);
            destroy(no_senders); destroy(ep_chk.moved.name); destroy(ep_chk.callback.name); destroy(ep);
            union message wait_cmd = receive(in.moved.name, EP_WAIT, (unsigned)parent);
            send_reply_port(wait_cmd.h.msgh_remote_port, EP_ACK, 0, 0);
        } else if (cmd.h.msgh_id == EP_CONNECT && !strcmp(role, "WebContent")) {
            /* WebContent connects directly to Networking's delegated XPCEndpoint. */
            mach_port_t ep = msg_port0(&cmd);
            mach_port_t ep_chan = receive_port(), ep_cb = receive_port();
            assert(!ipc_port_insert_right(ipc_task_self(), ep_chan, ep_chan, MACH_MSG_TYPE_MAKE_SEND));
            struct checkin ep_chk = {
                .base = {.header = {.msgh_bits = MACH_MSGH_BITS_COMPLEX | MACH_MSG_TYPE_COPY_SEND,
                                    .msgh_size = sizeof(ep_chk), .msgh_remote_port = ep, .msgh_id = CHECK_IN},
                         .body = {2}},
                .moved = {.name = ep_chan, .disposition = MACH_MSG_TYPE_MOVE_RECEIVE},
                .callback = {.name = ep_cb, .disposition = MACH_MSG_TYPE_MAKE_SEND}
            };
            send_message(&ep_chk.base.header);
            /* Client-side WebKit::XPCEndpointClient check: receive Networking's message and check Networking's audit token. */
            uint32_t net_tok[8];
            (void)receive_with_audit(ep_cb, EP_PING, UINT32_MAX, net_tok);
            uint32_t net_pid = net_tok[5];
            assert(net_pid != (uint32_t)parent && net_pid != (uint32_t)getpid() && net_tok[7] == 1u);
            assert_webkit_entitlements((int)net_pid, net_tok);
            assert_no_webkit_entitlements((int)getpid(), self_tok);
            assert_no_webkit_entitlements(1, pid1_tok);
            /* Close channel so Networking observes disconnect and revokes WebContent's peer authorization. */
            destroy(ep_chan); destroy(ep_cb); destroy(ep);
            send_reply_port(cmd.h.msgh_remote_port, EP_ACK, 0, 0);
        } else if (cmd.h.msgh_id == LOG_STREAM_REQ && !strcmp(role, "WebContent")) {
            /* WebProcessProxy_CreateLogStream (3838): 1 mem_entry + 2 semaphores across exec'd WebContent. */
            int mfd = memfd_create("wk-log-stream", MFD_CLOEXEC);
            assert(mfd >= 0 && ftruncate(mfd, 16384) == 0);
            char *va = mmap(NULL, 16384, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0);
            assert(va != MAP_FAILED);
            strcpy(va, "wk-log-stream-open");
            struct ipc_mem_entry me = { .fd = mfd, .prot = PROT_READ | PROT_WRITE, .offset = 0, .size = 16384 };
            mach_port_t mem_port = ipc_mem_entry_create(&me);
            assert(mem_port != MACH_PORT_NULL);
            mach_port_t sem_wake = MACH_PORT_NULL, sem_reply = MACH_PORT_NULL;
            assert(ipc_sem_create(0, 0, &sem_wake) == KERN_SUCCESS);
            assert(ipc_sem_create(0, 0, &sem_reply) == KERN_SUCCESS);
            struct {
                mach_msg_base_t base;
                mach_msg_port_descriptor_t descs[3];
            } msg = {
                .base = {
                    .header = {
                        .msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0) | MACH_MSGH_BITS_COMPLEX,
                        .msgh_size = sizeof(msg),
                        .msgh_remote_port = cmd.h.msgh_remote_port,
                        .msgh_id = LOG_STREAM_CREATE
                    },
                    .body = { 3u }
                },
                .descs = {
                    { .name = mem_port, .disposition = MACH_MSG_TYPE_MOVE_SEND, .type = MACH_MSG_PORT_DESCRIPTOR },
                    { .name = sem_wake, .disposition = MACH_MSG_TYPE_COPY_SEND, .type = MACH_MSG_PORT_DESCRIPTOR },
                    { .name = sem_reply, .disposition = MACH_MSG_TYPE_COPY_SEND, .type = MACH_MSG_PORT_DESCRIPTOR }
                }
            };
            send_message(&msg.base.header);
            /* UIProcess waits on sem_wake before signaling sem_reply, so poll timeout is race-free. */
            assert(ipc_sem_wait(sem_reply, NULL, 1, 0, 0) == 49 /* KERN_OPERATION_TIMED_OUT */);
            assert(ipc_sem_signal(sem_wake) == KERN_SUCCESS);
            assert(ipc_sem_wait(sem_reply, NULL, 1, 5, 0) == KERN_SUCCESS);
            assert(strcmp(va, "uiprocess-ack-3838") == 0);
            assert(ipc_sem_signal(sem_wake) == KERN_SUCCESS);
            assert(ipc_sem_destroy(sem_wake) == KERN_SUCCESS);
            assert(ipc_sem_destroy(sem_reply) == KERN_SUCCESS);
            assert(munmap(va, 16384) == 0);
        }
    }
    for (;;) pause();
}

static struct webkit_relay_result handshake_channel(unsigned op, mach_port_t *out_channel) {
    struct webkit_relay_result child = {0};
    assert(!ctl(op, 0, 0, &child) && child.pid && child.port && child.token);
    mach_port_t channel = receive_port(), callback = receive_port(), server = receive_port(), reply;
    struct kevent_qos_s note = { .filter=EVFILT_MACHPORT, .fflags=0x0700000e, .qos=4 };
    note.udata = (uintptr_t)&note;
    mach_port_options_t opts = { .flags=MPO_CONTEXT_AS_GUARD | MPO_STRICT | MPO_IMMOVABLE_RECEIVE };
    assert(!ipc_port_construct(ipc_task_self(), &opts, note.udata, &reply));
    note.ident = reply;
    assert(!ipc_port_set_attributes(ipc_task_self(), channel, MACH_PORT_LIMITS_INFO, &(mach_port_limits_t){17}, 1));
    assert(!ipc_port_insert_right(ipc_task_self(), channel, channel, MACH_MSG_TYPE_MAKE_SEND));
    struct checkin check = {
        .base = {.header = {.msgh_bits = MACH_MSGH_BITS_COMPLEX | MACH_MSG_TYPE_COPY_SEND, .msgh_size = sizeof(check),
                             .msgh_remote_port = child.port, .msgh_id = CHECK_IN}, .body = {2}},
        .moved = {.name = channel, .disposition = MACH_MSG_TYPE_MOVE_RECEIVE},
        .callback = {.name = callback, .disposition = MACH_MSG_TYPE_MAKE_SEND}
    };
    /* A later invalid descriptor must not move the first receive right. */
    check.callback.name = ipc_task_self(); /* valid local kobject, not transferable by relay */
    check.callback.disposition = MACH_MSG_TYPE_COPY_SEND;
    assert(ipc_msg(&check, MACH_SEND_MSG, sizeof(check), 0, 0, 0, 0, NULL, 0) == MACH_SEND_INVALID_RIGHT);
    assert(ipc_port_has_receive_right(channel));
    check.callback.name = callback;
    check.callback.disposition = MACH_MSG_TYPE_MAKE_SEND;
    send_message(&check.base.header);
    assert(!ipc_port_has_receive_right(channel));
    const uint16_t mode = EV_UDATA_SPECIFIC | EV_DISPATCH | EV_ONESHOT;
    reply_change(&note, mode | EV_VANISHED | EV_ADD | EV_ENABLE, 0);
    send_dict(channel, reply, "bootstrap", server, MACH_MSG_TYPE_MAKE_SEND);
    await_reply_note(&note);
    assert(delivered.flags == mode && delivered.fflags == MACH_RCV_TOO_LARGE && delivered.data == reply);
    union message m = receive(reply, XW_MSGH_ID_XPC_REPLY, child.pid);
    assert(delivered.ext[1] == m.h.msgh_size);
    assert(check_dict(&m, "process-finished-launching") == (op == WK_START_CONTENT ? MACH_PORT_NULL : server));
    if (op == WK_START_CONTENT) assert(m.h.msgh_size == 96);
    if (op == WK_START_CONTENT) {
        /* Disarmed reply acknowledged by libdispatch: atomic enable + delete. */
        reply_change(&note, mode | EV_DELETE | EV_ENABLE, 0);
    } else {
        /* Racing a disabled note: its re-enable delivers a terminal event,
         * not another Mach message. Darwin EINPROGRESS is 36. */
        reply_change(&note, mode | EV_DELETE, 36);
        reply_change(&note, mode | EV_ENABLE, 0);
        await_reply_note(&note);
        assert(delivered.flags == (mode | EV_DELETE) && !delivered.data && !delivered.fflags && !delivered.ext[1]);
    }
    reply_change(&note, mode | EV_DELETE | EV_ENABLE, 2 /* already removed */);
    assert(!ipc_port_destruct(ipc_task_self(), reply, 0, note.udata));
    if (out_channel) *out_channel = channel;
    else destroy(channel);
    destroy(callback); destroy(server);
    return child;
}
static struct webkit_relay_result handshake(unsigned op) {
    return handshake_channel(op, NULL);
}
static void invalidate(struct webkit_relay_result child) {
    mach_port_t dead = receive_port();
    assert(!ipc_port_request_notification(ipc_task_self(), child.port, MACH_NOTIFY_DEAD_NAME, 0, dead, MACH_MSG_TYPE_MAKE_SEND_ONCE, NULL));
    struct webkit_relay_result result = {0};
    assert(!ctl(WK_POLL, child.token, 0, &result) && result.pid == child.pid);
    assert(!ctl(WK_STOP, child.token, 0, &result));
    assert(waitpid(child.pid, NULL, WNOHANG) == -1 && errno == ECHILD);
    assert(!ctl(WK_STOP, child.token, 0, &result));
    (void)receive(dead, MACH_NOTIFY_DEAD_NAME, 0);
    destroy(child.port); destroy(dead);
}

static void death_of_parent(void) {
    /* Subreaper lets this test verify the actual adopted helper's wait
     * status. Create the middle parent before starting a relay worker. */
    assert(!prctl(PR_SET_CHILD_SUBREAPER, 1));
    int pipefd[2];
    assert(!pipe(pipefd));
    pid_t owner = fork();
    assert(owner >= 0);
    if (!owner) {
        close(pipefd[0]);
        struct webkit_relay_result child = handshake(WK_START_CONTENT);
        assert(write(pipefd[1], &child.pid, sizeof(child.pid)) == sizeof(child.pid));
        _exit(0);
    }
    close(pipefd[1]);
    uint32_t orphan;
    assert(read(pipefd[0], &orphan, sizeof(orphan)) == sizeof(orphan));
    close(pipefd[0]);
    int status;
    assert(waitpid(owner, &status, 0) == owner && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    assert(waitpid(orphan, &status, 0) == (pid_t)orphan && WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
}

static void test_lsk_env_preserves_dsc(void) {
    char token[] = "PTHREAD_PTR_MUNGE_TOKEN=0x12345678";
    const char *envp[] = {
        "IOSWINE_SYSROOT=/fixture/sysroot",
        "IOSWINE_DSC=/fixture/dyld_shared_cache_arm64e",
        "IOSWINE_IPC_TRACE=1",
        NULL
    };
    struct lsk_env env;
    assert(lsk_env_init(&env, envp, token) == 1);
    /* libpthread sees PTHREAD_PTR_MUNGE_TOKEN in the mutated envp slot... */
    assert(!strcmp(envp[1], token));
    /* ...while lsk_getenv still resolves the original IOSWINE_DSC for helpers. */
    assert(!strcmp(lsk_env_get(&env, "IOSWINE_DSC"), "/fixture/dyld_shared_cache_arm64e"));
    assert(!strcmp(lsk_env_get(&env, "IOSWINE_SYSROOT"), "/fixture/sysroot"));
    assert(!strcmp(lsk_env_get(&env, "PTHREAD_PTR_MUNGE_TOKEN"), "0x12345678"));

    /* Fallback slot when IOSWINE_DSC is absent still preserves overwritten var. */
    const char *envp2[] = { "IOSWINE_SYSROOT=/fixture/sysroot", "HOME=/fixture/home", NULL };
    assert(lsk_env_init(&env, envp2, token) == 0);
    assert(!strcmp(envp2[0], token));
    assert(!strcmp(lsk_env_get(&env, "IOSWINE_SYSROOT"), "/fixture/sysroot"));
    assert(!strcmp(lsk_env_get(&env, "HOME"), "/fixture/home"));

    /* Existing PTHREAD_PTR_MUNGE_TOKEN leaves IOSWINE_DSC untouched in envp. */
    const char *envp3[] = {
        "IOSWINE_DSC=/fixture/dyld_shared_cache_arm64e",
        "PTHREAD_PTR_MUNGE_TOKEN=0xdeadbeef",
        NULL
    };
    assert(lsk_env_init(&env, envp3, token) == 0);
    assert(!strcmp(envp3[0], "IOSWINE_DSC=/fixture/dyld_shared_cache_arm64e"));
    assert(!strcmp(lsk_env_get(&env, "IOSWINE_DSC"), "/fixture/dyld_shared_cache_arm64e"));
    assert(!strcmp(lsk_env_get(&env, "PTHREAD_PTR_MUNGE_TOKEN"), "0xdeadbeef"));
}

int main(int argc, char **argv) {
    alarm(20);
    if (argc == 3) {
        if (!strcmp(argv[1], "/fixture/early-exit")) return 7;
        helper(argv[2]); return 1;
    }
    test_lsk_env_preserves_dsc();
    assert(!sem_init(&worker_ready, 0, 0));
    kevent_init(); /* account for the process-wide kqueue poller FDs in the baseline */
    unsigned baseline = fd_count();
    int fd = open("/dev/null", O_RDONLY);
    assert(fd >= 0 && dup2(fd, SENTINEL_FD) == SENTINEL_FD && !close(fd));
    uint32_t self_tok[8], pid1_tok[8], ppid_tok[8];
    make_audit_token(self_tok, (uint32_t)getpid(), 1);
    make_audit_token(pid1_tok, 1, 1);
    make_audit_token(ppid_tok, (uint32_t)getppid(), 1);
    assert(!setenv("IOSWINE_WEBKIT_HELPER", "0", 1));
    assert(ctl(WK_START_CONTENT, 0, 0, &(struct webkit_relay_result){0}));
    /* Negative control: disabled WebKit mode grants no entitlements to anyone. */
    assert_no_webkit_entitlements(0, NULL);
    assert_no_webkit_entitlements((int)getpid(), self_tok);
    assert_no_webkit_entitlements(1, pid1_tok);
    assert_no_webkit_entitlements((int)getppid(), ppid_tok);
    assert(!setenv("IOSWINE_WEBKIT_HELPER", "1", 1) && !setenv("IOSWINE_LOADER", "/no/such/loader", 1));
    assert(!setenv("IOSWINE_WEBKIT_HELPER_BIN", "/fixture/WebKitHelper", 1));
    assert(ctl(WK_START_CONTENT, 0, 0, &(struct webkit_relay_result){0}));
    /* Negative control: enabled env before any helper spawns grants no entitlements. */
    assert_no_webkit_entitlements((int)getpid(), self_tok);
    assert_no_webkit_entitlements(1, pid1_tok);
    assert(waitpid(-1, NULL, WNOHANG) == -1 && errno == ECHILD && fd_count() == baseline + 1);
    assert(!setenv("IOSWINE_WEBKIT_REPLY_TRACE", "1", 1) &&
           !setenv("IOSWINE_LOADER", "/proc/self/exe", 1) &&
           !setenv("IOSWINE_SYSROOT", "/fixture/sysroot", 1) &&
           !setenv("IOSWINE_DSC", "/fixture/dyld_shared_cache_arm64e", 1));
    /* A root UI process never spawns helpers, and nothing is forked. */
    webkit_relay_test_uid = 0;
    assert(ctl(WK_START_CONTENT, 0, 0, &(struct webkit_relay_result){0}) &&
           ctl(WK_START_NETWORK, 0, 0, &(struct webkit_relay_result){0}));
    assert(waitpid(-1, NULL, WNOHANG) == -1 && errno == ECHILD);
    webkit_relay_test_uid = -1;
    /* An inherited trust socket never reaches either helper directly. */
    assert(!setenv("IOSWINE_TRUST_SOCK", "/fixture/trust.sock", 1));
    death_of_parent();
    mach_port_t content_ch = MACH_PORT_NULL, network_ch = MACH_PORT_NULL;
    struct webkit_relay_result content = handshake_channel(WK_START_CONTENT, &content_ch);
    struct webkit_relay_result network = handshake_channel(WK_START_NETWORK, &network_ch);
    assert(content.pid != network.pid && content.token != network.token);

    /* UIProcess entitlement checks for active WebKit helpers + strict negative controls. */
    uint32_t content_tok[8], network_tok[8];
    make_audit_token(content_tok, content.pid, 1);
    make_audit_token(network_tok, network.pid, 1);
    assert_webkit_entitlements((int)content.pid, content_tok);
    assert_webkit_entitlements((int)network.pid, network_tok);
    assert_csops_malformed_controls((int)content.pid);
    assert_no_webkit_entitlements(0, NULL);
    assert_no_webkit_entitlements((int)getpid(), self_tok);
    assert_no_webkit_entitlements(1, pid1_tok);
    assert_no_webkit_entitlements((int)getppid(), ppid_tok);
    /* Toggling IOSWINE_WEBKIT_HELPER off immediately denies entitlements even for live children. */
    assert(!setenv("IOSWINE_WEBKIT_HELPER", "0", 1));
    assert_no_webkit_entitlements((int)content.pid, content_tok);
    assert_no_webkit_entitlements((int)network.pid, network_tok);
    assert(!setenv("IOSWINE_WEBKIT_HELPER", "1", 1));
    assert_webkit_entitlements((int)content.pid, content_tok);

    /* 3-process XPCEndpoint delegation: Networking -> UIProcess -> WebContent,
     * followed by direct WebContent <-> Networking check-in, entitlement checks
     * on BOTH sides, and disconnect revocation inside Networking. */
    mach_port_t ep_reply = receive_port();
    send_port_msg(network_ch, ep_reply, EP_SETUP, 0, 0);
    union message ep_msg = receive(ep_reply, EP_ACK, network.pid);
    mach_port_t delegated_ep = msg_port0(&ep_msg);
    send_port_msg(content_ch, ep_reply, EP_CONNECT, delegated_ep, MACH_MSG_TYPE_MOVE_SEND);
    (void)receive(ep_reply, EP_ACK, content.pid);
    send_port_msg(network_ch, ep_reply, EP_WAIT, 0, 0);
    (void)receive(ep_reply, EP_ACK, network.pid);

    /* Real exec'd WebContent -> UIProcess CreateLogStream (3838) mem_entry + 2 semaphores. */
    send_port_msg(content_ch, ep_reply, LOG_STREAM_REQ, 0, 0);
    union message ls_msg = receive(ep_reply, LOG_STREAM_CREATE, content.pid);
    mach_msg_port_descriptor_t ls_descs[3];
    assert((ls_msg.h.msgh_bits & MACH_MSGH_BITS_COMPLEX) &&
           ls_msg.h.msgh_size == sizeof(mach_msg_base_t) + sizeof(ls_descs));
    memcpy(ls_descs, ls_msg.bytes + sizeof(mach_msg_base_t), sizeof(ls_descs));
    struct ipc_mem_entry ls_me = {0};
    assert(ipc_mem_entry_lookup(ls_descs[0].name, &ls_me) == KERN_SUCCESS && ls_me.size == 16384);
    char *ls_va = mmap(NULL, ls_me.size, PROT_READ | PROT_WRITE, MAP_SHARED, ls_me.fd, (off_t)ls_me.offset);
    assert(!close(ls_me.fd) && ls_va != MAP_FAILED);
    assert(ipc_sem_wait(ls_descs[1].name, NULL, 1, 5, 0) == KERN_SUCCESS);
    assert(strcmp(ls_va, "wk-log-stream-open") == 0);
    strcpy(ls_va, "uiprocess-ack-3838");
    assert(ipc_sem_signal(ls_descs[2].name) == KERN_SUCCESS);
    assert(ipc_sem_wait(ls_descs[1].name, NULL, 1, 5, 0) == KERN_SUCCESS);
    assert(munmap(ls_va, ls_me.size) == 0);
    ipc_msg_destroy(&ls_msg);

    destroy(ep_reply); destroy(content_ch); destroy(network_ch);

    /* Invalidating WebContent immediately revokes its PID while Networking stays authorized. */
    invalidate(content);
    assert_no_webkit_entitlements((int)content.pid, content_tok);
    assert_webkit_entitlements((int)network.pid, network_tok);
    invalidate(network);
    assert_no_webkit_entitlements((int)network.pid, network_tok);

    assert(!setenv("IOSWINE_WEBKIT_HELPER_BIN", "/fixture/early-exit", 1));
    exit_before_attach = 1;
    assert(!ctl(WK_START_NETWORK, 0, 0, &network));
    assert(network.pid == (uint32_t)early_exit.si_pid);
    struct webkit_relay_result result = {0};
    assert(!ctl(WK_POLL, network.token, 0, &result) && !result.pid);
    assert(result.token == network.token && WIFEXITED(result.wait_status) && WEXITSTATUS(result.wait_status) == 7);
    assert(!ctl(WK_POLL, network.token, 0, &result) && !result.pid && !result.token);
    uint32_t early_tok[8];
    make_audit_token(early_tok, network.pid, 1);
    assert_no_webkit_entitlements((int)network.pid, early_tok);
    destroy(network.port);
    assert(waitpid(-1, NULL, WNOHANG) == -1 && errno == ECHILD);
    assert(!close(SENTINEL_FD));
    assert(fd_count() == baseline + 1); /* shared process-wide relay epoll, zero per-child FDs */
    assert(!sem_destroy(&worker_ready));
    puts("PASS WebContent + Networking fork/exec, guarded DISPATCH2 bootstrap/reply, delete ACK, peer PID, XPCEndpoint entitlements/revocation, invalidate and PDEATHSIG; no child or per-launch fd left");
    return 0;
}
