/* Private guest/ioswine ABI. No Apple export or dyld loader change. */
#pragma once
#include <stddef.h>
#include <stdint.h>

#define WEBKIT_RELAY_CTL "ioswine.webkit.relay.v1"
enum webkit_relay_op { WK_START_CONTENT = 1, WK_START_NETWORK, WK_ATTACH, WK_POLL, WK_STOP };
struct webkit_relay_request { uint32_t op, token, port; };
struct webkit_relay_result {
    uint32_t token, pid;
    union {
        uint32_t port;     /* START: owned send right */
        int32_t wait_status; /* POLL: raw wait4 status iff pid == 0 and token matches */
    };
};

/* Returns a Darwin errno; no side effects on a size query. */
__attribute__((visibility("hidden"))) int webkit_relay_control(void *out, size_t *out_size,
                                                             const void *input, size_t input_size);
/* A validated, imported relay frame; any OOL descriptor owns local storage. */
__attribute__((visibility("hidden"))) const char *webkit_relay_message_name(const void *msg, uint32_t size, uint32_t receive_name);
/* Mark an actual send-once return without acquiring kq_lock under ipc_lock. */
__attribute__((visibility("hidden"))) void kevent_trace_mach_reply(uint32_t port);
/* Under ipc_lock: returns 1 if pid is an active kernel-verified relay ingress peer. */
__attribute__((visibility("hidden"))) int ipc_relay_has_peer_locked(uint32_t pid);
/* Narrow csops/csops_audittoken handler for active WebKit helper/UIProcess peers.
 * Returns 1 if handled (*out_errno is 0 or a Darwin errno), 0 for unhandled ops. */
__attribute__((visibility("hidden"))) int webkit_relay_csops(int pid, uint32_t ops, void *useraddr,
                                                           size_t usersize, const void *audit_token,
                                                           int *out_errno);
/* IOSWINE_WEBKIT_REPLY_TRACE=1 in a process using the WebKit relay. */
__attribute__((visibility("hidden"))) int webkit_relay_tracing(void);
/* Under ipc_lock: 1 if pid is a live helper spawned by this process. */
__attribute__((visibility("hidden"))) int webkit_relay_child_locked(uint32_t pid);
