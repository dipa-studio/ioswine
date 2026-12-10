/* Stock daemon startup and bootstrap transport: no private launchd/ipc patches. */
#define main named_listener_regression_main
#include "launchd_listener_test.c"
#undef main
#include "dnssd_client.h"
#include <dirent.h>
#include <sys/wait.h>

static const char *setting, *value;
const char *lsk_getenv(const char *name) {
    return setting && !strcmp(name, setting) ? value : NULL;
}

static unsigned thread_count(void) {
    DIR *tasks = opendir("/proc/self/task");
    assert(tasks);
    unsigned count = 0;
    struct dirent *entry;
    while ((entry = readdir(tasks))) count += entry->d_name[0] != '.';
    assert(!closedir(tasks));
    return count;
}

static mach_port_name_t dns_lookup(int error) {
    request(LAUNCHD_ROUTINE_XPC_LOOKUP, DNSSD_SERVICE_NAME, 6, 0, 0, reply);
    return receive_reply(error, error ? 0 : MACH_MSG_TYPE_PORT_SEND);
}

static void test_opt_outs(void) {
    const char *options[][2] = {{"IOSWINE_NO_DNSSD", "1"}, {"IOSWINE_DNSSD_CAPTURE", "1"},
                                {"IOSWINE_DNSSD_RESULT", "address"}, {"IOSWINE_TRUST_LAUNCH", "declare"}};
    unsigned threads = thread_count();
    for (unsigned i = 0; i < sizeof(options) / sizeof(options[0]); i++) {
        setting = options[i][0];
        value = options[i][1];
        assert(!dnssd_init() && !dnssd_uds_active() && thread_count() == threads);
        dns_lookup(124);
        request(LAUNCHD_ROUTINE_XPC_CHECKIN, DNSSD_SERVICE_NAME, 6, 0, 0, reply);
        receive_reply(124, 0);
    }
    setting = NULL;
}

static void resolve_localhost(void) {
    mach_port_name_t dest = dns_lookup(0), endpoint, ack = new_receiver();
    mach_port_name_t connection = dnssd_client_handshake(dest, &endpoint);
    /* A libxpc client need not wait for the service to copy out w00t. */
    submit_start(connection, ack);
    received(ack, 0);
    received(endpoint, 1);
    assert(!ipc_port_deallocate(0, dest));
    assert(!ipc_port_deallocate(0, connection));
    assert(!ipc_port_destroy(0, endpoint));
    assert(!ipc_port_destroy(0, ack));
}

static void test_listener_generations(void) {
    unsigned initial_threads = thread_count();
    mach_port_name_t first;
    /* An existing capture-style bootstrap registration wins, and a failed
     * built-in check-in leaves no declaration or port behind. */
    mach_port_name_t capture = new_receiver();
    assert(!ipc_port_insert_right(0, capture, capture, MACH_MSG_TYPE_MAKE_SEND));
    request(LAUNCHD_ROUTINE_REGISTER, DNSSD_SERVICE_NAME, 7, 0, capture, reply);
    receive_reply(0, 0);
    assert(launchd_checkin_service(DNSSD_SERVICE_NAME, &first) == 16 && !first);
    assert(dns_lookup(0) == capture);
    assert(!ipc_port_destroy(0, capture));
    assert(!launchd_checkin_service(DNSSD_SERVICE_NAME, &first));
    assert(first && !ipc_port_destroy(0, first));

    /* Two pending 0x325s; consume the replies in reverse order. */
    mach_port_name_t probe_reply = new_receiver(), dns_reply = new_receiver();
    checkin(probe_reply);
    request(LAUNCHD_ROUTINE_XPC_CHECKIN, DNSSD_SERVICE_NAME, 6, 0, 0, dns_reply);
    checkin(reply);
    receive_reply(16, 0);
    request(LAUNCHD_ROUTINE_XPC_CHECKIN, DNSSD_SERVICE_NAME, 6, 0, 0, reply);
    receive_reply(16, 0);
    lookup(124);
    dns_lookup(124);

    reply = dns_reply;
    mach_port_name_t dns = receive_reply(0, MACH_MSG_TYPE_PORT_RECEIVE);
    assert(dns && dns_lookup(0) == dns);
    lookup(124);
    reply = probe_reply;
    mach_port_name_t probe = receive_reply(0, MACH_MSG_TYPE_PORT_RECEIVE);
    assert(probe && probe != dns && lookup(0) == probe);
    mach_port_name_t dc = test_handshake(dns, dns), pc = test_handshake(probe, probe);
    uint64_t policy = UINT64_MAX;
    assert(ipc_port_is_connection_for_service(ipc_task_self(), dc, probe, &policy) == KERN_FAILURE);
    assert(ipc_port_is_connection_for_service(ipc_task_self(), pc, dns, &policy) == KERN_FAILURE);
    assert(policy == UINT64_MAX);

    /* After a receive-right move, destroying the old send-only name must not
     * tear down the new receiver or change the service identity. */
    mach_port_name_t relay = new_receiver();
    struct { mach_msg_base_t base; mach_msg_port_descriptor_t port; } transfer = {
        .base = {{.msgh_bits = MACH_MSGH_BITS_COMPLEX | MACH_MSG_TYPE_MAKE_SEND,
                  .msgh_size = sizeof(transfer), .msgh_remote_port = relay}, {1}},
        .port = {.name = dns, .disposition = MACH_MSG_TYPE_MOVE_RECEIVE},
    };
    assert(!ipc_msg(&transfer, MACH_SEND_MSG, sizeof(transfer), 0, 0, 0, 0, NULL, 0));
    assert(!ipc_port_destroy(0, dns));
    message moved;
    assert(!ipc_msg(&moved, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(moved), relay, 0, 0, NULL, 0));
    memcpy(&transfer, &moved, sizeof(transfer));
    dns = transfer.port.name;
    assert(dns && dns_lookup(0) == dns);
    assert(!ipc_port_is_connection_for_service(ipc_task_self(), dc, dns, &policy));

    /* Destroy DNS while a lookup reply is queued and the probe is still live. */
    request(LAUNCHD_ROUTINE_XPC_LOOKUP, DNSSD_SERVICE_NAME, 6, 0, 0, reply);
    struct ipc_port *old = ipc_port_from_name(dns);
    assert(!ipc_port_destroy(0, dns) && !old->in_use);
    assert(!receive_reply(0, MACH_MSG_TYPE_PORT_SEND));
    dns_lookup(124);
    assert(lookup(0) == probe);
    request(LAUNCHD_ROUTINE_XPC_CHECKIN, DNSSD_SERVICE_NAME, 6, 0, 0, reply);
    dns = receive_reply(0, MACH_MSG_TYPE_PORT_RECEIVE);
    assert(dns && ipc_port_from_name(dns) == old);
    assert(ipc_port_is_connection_for_service(ipc_task_self(), dc, dns, &policy) == KERN_FAILURE);
    assert(!ipc_port_is_connection_for_service(ipc_task_self(), pc, probe, &policy));
    assert(!launchd_checkin_service("org.ioswine.test.third", &first));
    assert(!launchd_checkin_service("org.ioswine.test.fourth", &first));
    assert(launchd_checkin_service("org.ioswine.test.fifth", &first) == KERN_RESOURCE_SHORTAGE && !first);
    assert(!dnssd_start(dns, ipc_service_send));
    resolve_localhost();
    assert(!ipc_port_destroy(0, dns));
    for (unsigned i = 0; i < 2000 && thread_count() != initial_threads; i++) usleep(1000);
    assert(thread_count() == initial_threads);
    dns_lookup(124);
    assert(lookup(0) == probe);
    assert(!dnssd_init() && dnssd_uds_active()); /* new generation, old name has no receiver */
    mach_port_name_t replacement = dns_lookup(0);
    assert(replacement != dns && !ipc_port_deallocate(0, replacement));
    resolve_localhost();
    assert(lookup(0) == probe);
    assert(!ipc_port_destroy(0, replacement));
    for (unsigned i = 0; i < 2000 && thread_count() != initial_threads; i++) usleep(1000);
    assert(thread_count() == initial_threads && !dnssd_uds_active());
    assert(!dnssd_init() && dnssd_uds_active());
    resolve_localhost();
}

int main(void) {
    reply = new_receiver();
    /* A rejected bootstrap envelope used to complete the send without ever
     * making this receive right readable. Exercise real enqueue/copyout. */
    message malformed = {0};
    malformed.h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE);
    malformed.h.msgh_remote_port = 0x203;
    malformed.h.msgh_local_port = reply;
    malformed.h.msgh_id = XW_MSGH_ID_XPC | LAUNCHD_ROUTINE_XPC_LOOKUP;
    assert(!ipc_msg(&malformed, MACH_SEND_MSG, sizeof(malformed.h), 0, 0, 0, 0, NULL, 0));
    receive_reply(22, 0);
    test_opt_outs();
    pid_t child = fork(); /* independent process-lifetime service */
    assert(child >= 0);
    if (!child) {
        alarm(8);
        test_listener_generations();
        _exit(0);
    }
    int status;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));

    alarm(8);
    setting = "IOSWINE_DNSSD_UDS";
    value = "0";
    assert(!dnssd_init() && !dnssd_uds_active());
    resolve_localhost();
    setting = NULL;
    assert(!dnssd_init() && dnssd_uds_active());
    unsigned threads = thread_count();
    assert(!dnssd_init() && thread_count() == threads);
    request(LAUNCHD_ROUTINE_XPC_CHECKIN, DNSSD_SERVICE_NAME, 6, 0, 0, reply);
    receive_reply(16, 0);
    resolve_localhost();
    puts("dnssd_registration_test: stock startup, early request, listener restart, stale rights and opt-outs passed");
    return 0;
}
