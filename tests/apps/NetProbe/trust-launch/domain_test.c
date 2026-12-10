/* Reuse the NamedListenerProbe host fixture's real Mach/XPC envelope builders,
 * receive-right assertions and unrelated service stubs. No Apple listener is
 * registered by the stock shim. The private declaration test uses only local
 * host-generated traffic; no Apple executable is loaded. */
#define main named_listener_regression_main
#include "../../../host/launchd_listener_test.c"
#undef main
#include <sys/wait.h>

static const char trustd[] = "com.apple.trustd";
static const char local_alias[] = "org.ioswine.test.trust-launch-local";

/* The stock build does not read this; the private observer latches it at
 * first dispatch just as it reads the guest environment in __libkernel_init. */
const char *lsk_getenv(const char *name) { return getenv(name); }

static void check_domain(void) {
    request(LAUNCHD_ROUTINE_DOMAIN_INFO, "", 6, 0, 0, reply);
    message m;
    xw_envelope env;
    xw_reader r;
    xw_dict_iter it;
    xw_value v;
    const char *key;
    assert(!ipc_msg(&m, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(m), reply, 0, 0, NULL, 0));
    assert(!xw_envelope_parse(&m, m.h.msgh_size, &env));
    assert(env.local == reply && env.id == XW_MSGH_ID_XPC_REPLY && !env.ndescs);
    assert(!xw_reader_init(&r, env.payload, env.payload_len, NULL, 0));
    assert(!xw_dict_iter_init(&r, &it) && xw_dict_next(&it, &key, &v) == 0);
}

static void unknown(unsigned routine, const char *name, unsigned domain_type) {
    request(routine, name, domain_type, 0, 0, reply);
    receive_reply(124, 0);
}

static void dynamic_registration(void) {
    mach_port_t plain = new_receiver();
    assert(!ipc_port_insert_right(0, plain, plain, MACH_MSG_TYPE_MAKE_SEND));
    request(LAUNCHD_ROUTINE_REGISTER, local_alias, 7, 0, plain, reply);
    receive_reply(0, 0);
    request(LAUNCHD_ROUTINE_XPC_LOOKUP, local_alias, 6, 0, 0, reply);
    mach_port_t peer = receive_reply(0, MACH_MSG_TYPE_PORT_SEND);
    assert(peer == plain);
    unknown(LAUNCHD_ROUTINE_XPC_CHECKIN, local_alias, 6);

    mach_port_options_t opts = {.flags = MPO_CONNECTION_PORT, .service_port_name = peer};
    mach_port_t connection;
    uint64_t filter = UINT64_MAX;
    assert(!ipc_port_construct(ipc_task_self(), &opts, 0, &connection));
    assert(ipc_port_is_connection_for_service(ipc_task_self(), connection, plain, &filter) == KERN_FAILURE);
    assert(filter == UINT64_MAX);
}

static void fresh_exec(const char *role) {
    pid_t child = fork();
    assert(child >= 0);
    if (child == 0) {
        /* Fork alone would copy the parent's initialized C globals. */
        execl("/proc/self/exe", "domain-test", role, (char *)NULL);
        _exit(127);
    }
    int status;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
}

static void declared_listener(void) {
    check_domain();
    unknown(LAUNCHD_ROUTINE_CHECKIN, trustd, 7);
    unknown(LAUNCHD_ROUTINE_XPC_CHECKIN, trustd, 7);
    unknown(LAUNCHD_ROUTINE_XPC_CHECKIN, LAUNCHD_TEST_LISTENER, 6);
    unknown(LAUNCHD_ROUTINE_XPC_CHECKIN, "com.apple.trustd.agent", 6);

    request(LAUNCHD_ROUTINE_XPC_CHECKIN, trustd, 6, 0, 0, reply);
    /* Lookup while the check-in reply is still queued. */
    request(LAUNCHD_ROUTINE_XPC_LOOKUP, trustd, 6, 0, 0, reply);
    mach_port_t listener = receive_reply(0, MACH_MSG_TYPE_PORT_RECEIVE);
    assert(listener);
    receive_reply(124, 0);
    request(LAUNCHD_ROUTINE_XPC_CHECKIN, trustd, 6, 0, 0, reply);
    receive_reply(16, 0);
    request(LAUNCHD_ROUTINE_XPC_LOOKUP, trustd, 6, 0, 0, reply);
    assert(test_handshake(listener, receive_reply(0, MACH_MSG_TYPE_PORT_SEND)));
    fresh_exec("declared-peer");
    request(LAUNCHD_ROUTINE_XPC_LOOKUP, trustd, 6, 0, 0, reply);
    assert(receive_reply(0, MACH_MSG_TYPE_PORT_SEND) == listener);
    assert(!ipc_port_destroy(0, listener));
    unknown(LAUNCHD_ROUTINE_XPC_LOOKUP, trustd, 6);
    puts("private declaration: pending lookup 124, delivered receive right, duplicate 16, local w00t, dead lookup 124");
}

int main(int argc, char **argv) {
    alarm(10);
    reply = new_receiver();
    if (argc == 2 && !strcmp(argv[1], "declared-helper")) {
        declared_listener();
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "declared-peer")) {
        unknown(LAUNCHD_ROUTINE_XPC_LOOKUP, trustd, 6);
        return 0;
    }
    check_domain();
    unknown(LAUNCHD_ROUTINE_XPC_CHECKIN, trustd, 6);
    unknown(LAUNCHD_ROUTINE_CHECKIN, trustd, 7);
    unknown(LAUNCHD_ROUTINE_XPC_LOOKUP, trustd, 6);

    if (argc == 2 && !strcmp(argv[1], "fresh-client")) {
        /* The parent still holds its listener and has published its alias. */
        lookup(124);
        unknown(LAUNCHD_ROUTINE_XPC_LOOKUP, local_alias, 6);
        checkin(reply);
        assert(receive_reply(0, MACH_MSG_TYPE_PORT_RECEIVE));
        return 0;
    }
    assert(argc == 1);
    checkin(reply);
    mach_port_t listener = receive_reply(0, MACH_MSG_TYPE_PORT_RECEIVE);
    assert(listener);
    checkin(reply);
    receive_reply(16, 0); /* duplicate in the same bootstrap namespace */
    mach_port_t peer = lookup(0);
    assert(test_handshake(listener, peer)); /* authentic local w00t + connection identity */
    dynamic_registration();

    fresh_exec("fresh-client");
    /* The child's independent check-in/death changed neither parent port. */
    assert(lookup(0) == peer);
    request(LAUNCHD_ROUTINE_XPC_LOOKUP, local_alias, 6, 0, 0, reply);
    assert(receive_reply(0, MACH_MSG_TYPE_PORT_SEND));
    puts("domain test: 0x388 empty, trustd check-in/lookup 124; local w00t passes; listener and dynamic alias invisible across exec");
    return 0;
}
