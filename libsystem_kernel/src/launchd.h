#pragma once
#include <stdint.h>
#include <stddef.h>
#include "ipc.h"

#define LAUNCHD_ROUTINE_REGISTER    0xcc
#define LAUNCHD_ROUTINE_CHECKIN     0xce
#define LAUNCHD_ROUTINE_LOOKUP      0xcf
#define LAUNCHD_ROUTINE_XPC_LOOKUP  0x324
#define LAUNCHD_ROUTINE_XPC_CHECKIN 0x325
#define LAUNCHD_ROUTINE_DOMAIN_INFO 0x388
/* 23G90 libxpc: _xpc_connection_copy_attrs (0x197f89dfc) treats 113 as a
 * silent "no attributes"; _xpc_init_pid_domain (0x197f9ae40) and
 * _xpc_uncork_pid_domain_locked (0x197f99f54) ignore every result but 0x20. */
#define LAUNCHD_ROUTINE_COPY_ATTRS  0x2c8
#define LAUNCHD_ROUTINE_PID_DOMAIN_INIT   0x322
#define LAUNCHD_ROUTINE_PID_DOMAIN_UNCORK 0x323
#define LAUNCHD_ERR_NO_SUCH_SERVICE 113

/* The first declaration can be renamed by private guest fixtures. */
#define LAUNCHD_TEST_LISTENER "org.ioswine.test.named-listener"
#define LAUNCHD_LISTENERS 4

/* Slot and generation tokens have the same lifetime rules as Mach descriptors.
 * All fields are protected by ipc_lock; name has process lifetime. */
struct launchd_listener {
    const char *name;
    uint32_t port[2];
    struct ipc_kmsg *pending;
    uint32_t reply_dest[2];
};
extern struct launchd_listener launchd_listeners[LAUNCHD_LISTENERS];
int ioswine_declare_pasted(void);

/* Declare an in-process service and claim its receive right atomically.
 * The service name must have process lifetime. */
int launchd_checkin_service(const char *name, mach_port_name_t *receive);
mach_port_name_t ipc_launchd_copyout_listener_locked(struct launchd_listener *listener);

/* Called under ipc_lock. A pending check-in reserves only this declaration;
 * peers can look up its port once its receive right has been delivered. */
struct ipc_port *ipc_named_listener_lookup_locked(const struct launchd_listener *listener);
/* Private fixtures observe the first (renamable) declaration. */
struct ipc_port *ipc_launchd_listener_lookup_locked(void);
/* Resolve a saved registration without reviving a destroyed port slot. */
struct ipc_port *ipc_desc_load_port(const uint8_t *desc_ptr);

/* Service entry for table hook (future services can register real ports here) */
typedef struct {
    const char *name;
    struct ipc_port *(*get_port)(void);
} launchd_service_t;

/* Ordinary reply: 1. Deferred check-in: LAUNCHD_CHECKIN_REPLY + slot,
 * so IPC attaches it to the declaration only if it actually enqueues it.
 * No reply/error: 0. The return value is internal, never sent on the wire. */
#define LAUNCHD_CHECKIN_REPLY 2
int launchd_process_msg(const mach_msg_header_t *hdr, uint32_t send_size,
                        uint8_t *reply_buf, uint32_t max_reply_size,
                        uint32_t *out_reply_size);
