/* WebKit helper -> UI process -> broker trust relay (085).
 * The UI LSK listens on $TMPDIR/ioswine-trust-<pid>.sock. Only a live helper
 * (webkit_relay_child_locked) is served; its op-8 frame reaches the broker
 * with the UI's own increasing request ID, and the reply returns with the
 * helper's ID and the broker's authenticated daemon PID. */
#define _GNU_SOURCE 1
#include <assert.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#include "trust_bridge.h"
#include "svchost.h"
#include "ipc.h"
#include "xpcwire.h"

int trust_bridge_init(void);
void trust_bridge_log_reply(const struct trust_bridge_frame *f);

static volatile int allowed_pid;
int webkit_relay_child_locked(uint32_t pid) { return allowed_pid && (int)pid == allowed_pid; }

mach_port_name_t svchost_lookup_port(const char *name) { (void)name; return 0; }
int svchost_register(const char *name, svchost_handler_t h, void *ctx, mach_port_name_t *out) {
    (void)name; (void)h; (void)ctx; (void)out; return 0;
}
int __wrap_trust_bridge_register_service(mach_port_name_t *out) {
    mach_port_name_t p = 0;
    assert(!ipc_port_allocate(0, MACH_PORT_RIGHT_RECEIVE, &p));
    *out = p;
    return 0;
}

static char broker_path[108];
static uint64_t broker_ids[8];
static int broker_count;

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
static void put32(uint8_t *p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }

static void read_all(int fd, uint8_t *p, size_t n) {
    while (n) { ssize_t r = read(fd, p, n); assert(r > 0); p += r; n -= (size_t)r; }
}

static uint32_t build(uint8_t *buf, int request) {
    xw_builder b;
    xw_builder_init(&b, buf, 4096);
    xw_dict_begin(&b);
    if (request) xw_dict_add_uint64(&b, "operation", 8);
    else xw_dict_add_int64(&b, "result", 1);
    xw_dict_end(&b);
    return b.len;
}

static void header(uint8_t h[32], uint64_t id, uint32_t msgid, uint32_t total) {
    memset(h, 0, 32);
    put32(h, 0x54423831);
    put32(h + 4, (uint32_t)(id >> 32));
    put32(h + 8, (uint32_t)id);
    put32(h + 12, msgid);
    put32(h + 24, total);
    put32(h + 28, total);
}

/* Fake broker: TB81 request in, TPI1(daemon 4242) + TB81 reply out. */
static void *broker(void *arg) {
    int server = (int)(intptr_t)arg;
    for (;;) {
        int fd = accept(server, NULL, NULL);
        if (fd < 0) continue;
        uint8_t h[32], body[4096];
        read_all(fd, h, 32);
        uint64_t id = (uint64_t)be32(h + 4) << 32 | be32(h + 8);
        uint32_t total = be32(h + 28);
        assert(total <= sizeof(body));
        read_all(fd, body, total);
        broker_ids[broker_count++] = id;
        uint8_t auth[8];
        put32(auth, 0x54504931); put32(auth + 4, 4242);
        uint32_t n = build(body, 0);
        header(h, id, XW_MSGH_ID_XPC_REPLY, n);
        assert(write(fd, auth, 8) == 8 && write(fd, h, 32) == 32 && write(fd, body, n) == (ssize_t)n);
        shutdown(fd, SHUT_WR);
        close(fd);
    }
    return NULL;
}

static int connect_proxy(const char *path) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    strcpy(a.sun_path, path);
    assert(!connect(fd, (void *)&a, sizeof(a)));
    return fd;
}

/* Child process: plays the Networking helper's LSK client. */
static int helper_request(const char *path, uint64_t id) {
    int fd = connect_proxy(path);
    uint8_t h[32], body[4096];
    uint32_t n = build(body, 1);
    header(h, id, TRUST_BRIDGE_CALL, n);
    if (write(fd, h, 32) != 32 || write(fd, body, n) != (ssize_t)n) { close(fd); return 0; }
    shutdown(fd, SHUT_WR);
    uint8_t auth[8];
    ssize_t r = read(fd, auth, 8);
    if (r != 8) { close(fd); return 0; }
    assert(be32(auth) == 0x54504931 && be32(auth + 4) == 4242);
    read_all(fd, h, 32);
    assert(be32(h) == 0x54423831 && ((uint64_t)be32(h + 4) << 32 | be32(h + 8)) == id);
    assert(be32(h + 12) == XW_MSGH_ID_XPC_REPLY);
    close(fd);
    return 1;
}

static void *drain_backlog(void *arg) {
    usleep(30000);
    int fd = accept(*(int *)arg, NULL, NULL);
    assert(fd >= 0);
    close(fd);
    return NULL;
}

static void check_connect_retry(int server) {
    assert(!listen(server, 0));
    int queued = trust_bridge_socket(broker_path, trust_bridge_now() + 1000);
    assert(queued >= 0);
    int64_t deadline = trust_bridge_now() + 30;
    assert(trust_bridge_socket(broker_path, deadline) < 0 && trust_bridge_now() >= deadline);
    pthread_t drain;
    assert(!pthread_create(&drain, NULL, drain_backlog, &server));
    int retried = trust_bridge_socket(broker_path, trust_bridge_now() + 1000);
    assert(retried >= 0 && !pthread_join(drain, NULL));
    int peer = accept(server, NULL, NULL);
    assert(peer >= 0);
    close(peer); close(retried); close(queued);
}

static void check_operation_diagnostic(void) {
    struct trust_bridge_frame *f = calloc(1, sizeof(*f));
    assert(f);
    f->msgid = TRUST_BRIDGE_CALL;
    int channel[2];
    assert(!pipe(channel));
    int saved = dup(STDERR_FILENO);
    assert(saved >= 0 && dup2(channel[1], STDERR_FILENO) >= 0);
    close(channel[1]);
    for (unsigned i = 0; i < 3; ++i) {
        xw_builder b;
        assert(!xw_builder_init(&b, f->bytes, sizeof(f->bytes)) && !xw_dict_begin(&b));
        assert(!xw_dict_add_uint64(&b, "operation", i == 0 ? 8 : 0x72));
        if (i == 2) assert(!xw_dict_add_string(&b, "auditToken", "invalid"));
        assert(!xw_dict_end(&b));
        f->cpx = b.len;
        assert(trust_bridge_unsupported_op(f) == (i == 1));
    }
    assert(dup2(saved, STDERR_FILENO) >= 0);
    close(saved);
    char log[256];
    const char expected[] = "[trust-bridge] unsupported operation=0x0000000000000072\n";
    assert(read(channel[0], log, sizeof(log)) == sizeof(expected) - 1);
    assert(!memcmp(log, expected, sizeof(expected) - 1));
    close(channel[0]);
    free(f);
}

static void check_reply_diagnostic(void) {
    struct trust_bridge_frame *f = calloc(1, sizeof(*f));
    assert(f);
    f->msgid = XW_MSGH_ID_XPC_REPLY;
    int channel[2];
    assert(!pipe(channel));
    int saved = dup(STDERR_FILENO);
    assert(saved >= 0 && dup2(channel[1], STDERR_FILENO) >= 0);
    close(channel[1]);
    static const int64_t results[] = { 1, 4, 5, 6 };
    for (unsigned i = 0; i < sizeof(results) / sizeof(results[0]); ++i) {
        xw_builder b;
        assert(!xw_builder_init(&b, f->bytes, sizeof(f->bytes)) && !xw_dict_begin(&b));
        assert(!xw_dict_add_int64(&b, "result", results[i]) && !xw_dict_end(&b));
        f->cpx = b.len;
        trust_bridge_log_reply(f);
    }
    /* Error reply: logs numeric code only, never domain or userinfo. */
    {
        xw_builder b;
        assert(!xw_builder_init(&b, f->bytes, sizeof(f->bytes)) && !xw_dict_begin(&b));
        assert(!xw_dict_add_dict_begin(&b, "error") &&
               !xw_dict_add_string(&b, "domain", "NSOSStatusErrorDomain") &&
               !xw_dict_add_int64(&b, "code", -4) && !xw_dict_end(&b) &&
               !xw_dict_end(&b));
        f->cpx = b.len;
        trust_bridge_log_reply(f);
    }
    /* Invalid reply (neither result nor error): silent. */
    {
        xw_builder b;
        assert(!xw_builder_init(&b, f->bytes, sizeof(f->bytes)) && !xw_dict_begin(&b));
        assert(!xw_dict_add_uint64(&b, "other", 1) && !xw_dict_end(&b));
        f->cpx = b.len;
        trust_bridge_log_reply(f);
    }
    assert(dup2(saved, STDERR_FILENO) >= 0);
    close(saved);
    char log[256];
    const char expected[] =
        "[trust-bridge] op=8 result=5\n"
        "[trust-bridge] op=8 result=6\n"
        "[trust-bridge] op=8 error=-4\n";
    ssize_t got = read(channel[0], log, sizeof(log));
    assert(got == (ssize_t)(sizeof(expected) - 1));
    assert(!memcmp(log, expected, sizeof(expected) - 1));
    close(channel[0]);
    free(f);
}

int main(void) {
    check_operation_diagnostic();
    check_reply_diagnostic();
    struct trust_replay_window window = {0};
    assert(trust_accept_id(&window, 2) && trust_accept_id(&window, 1));
    assert(trust_accept_id(&window, 4) && trust_accept_id(&window, 3));
    assert(!trust_accept_id(&window, 2) && !trust_accept_id(&window, 0));
    assert(trust_accept_id(&window, 70) && trust_accept_id(&window, 7));
    assert(!trust_accept_id(&window, 6) && !trust_accept_id(&window, 7));
    signal(SIGPIPE, SIG_IGN); /* a refused peer may be closed before it writes */
    char dir[] = "/tmp/opencode/trustproxyXXXXXX";
    if (!mkdtemp(dir)) { strcpy(dir, "/tmp/trustproxyXXXXXX"); assert(mkdtemp(dir)); }
    snprintf(broker_path, sizeof(broker_path), "%s/broker.sock", dir);
    int server = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    strcpy(a.sun_path, broker_path);
    assert(!bind(server, (void *)&a, sizeof(a)));
    check_connect_retry(server);
    assert(!listen(server, 8));
    pthread_t t;
    assert(!pthread_create(&t, NULL, broker, (void *)(intptr_t)server));

    setenv("IOSWINE_TRUST_SOCK", broker_path, 1);
    setenv("IOSWINE_WEBKIT_HELPER", "1", 1);
    unsetenv("IOSWINE_WEBKIT_CHILD_FD");
    setenv("TMPDIR", dir, 1);
    ipc_init();
    assert(!trust_bridge_init());
    const char *path = trust_bridge_helper_socket();
    assert(path && strstr(path, dir) == path && strstr(path, "/ioswine-trust-"));

    /* A process that is not a live helper gets no answer. */
    pid_t pid = fork();
    if (!pid) _exit(helper_request(path, 7) ? 1 : 0);
    int st;
    assert(waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0);
    assert(broker_count == 0);

    /* Live helpers: two independent ID sequences (both start at 1) reach the
     * broker as one strictly increasing UI sequence. */
    for (int round = 0; round < 2; ++round) {
        int ready[2];
        assert(!pipe(ready));
        pid = fork();
        if (!pid) {
            char go;
            close(ready[1]);
            assert(read(ready[0], &go, 1) == 1);
            _exit(helper_request(path, 1) && helper_request(path, 2) ? 0 : 1);
        }
        close(ready[0]);
        allowed_pid = pid;
        assert(write(ready[1], "g", 1) == 1);
        close(ready[1]);
        assert(waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0);
        allowed_pid = 0;
    }
    assert(broker_count == 4);
    for (int i = 1; i < broker_count; ++i) assert(broker_ids[i] > broker_ids[i - 1]);
    printf("PASS helper trust proxy: non-helper refused, 2 helpers x 2 requests relayed with one increasing broker ID sequence\n");
    return 0;
}
