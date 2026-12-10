/* Freestanding op-8-only client bridge to an authenticated external trustd broker.
 * Activated strictly when IOSWINE_TRUST_SOCK is set to an absolute socket path. */
#pragma once
#include "ipc.h"
#include "xpcwire.h"

enum {
    TRUST_BRIDGE_MAX = 512 * 1024,
    TRUST_BRIDGE_PAGE = 16384,
    TRUST_BRIDGE_JOBS = 16,
    TRUST_BRIDGE_WORKERS = 4,
    TRUST_BRIDGE_CALL = 0x40000000
};

/* bytes[] = exact CPX dictionary, followed by logical bytes of each data
 * memory entry in descriptor order. No port name, VM address or credential. */
struct trust_bridge_frame {
    int64_t deadline; /* local enqueue deadline, never serialized */
    uint64_t id;
    uint32_t msgid, ool, count, cpx, total;
    uint32_t lengths[XW_MAX_DESCS]; /* derived from CPX, never trusted from wire */
    uint8_t bytes[TRUST_BRIDGE_MAX];
};

int trust_bridge_init(void);
int trust_bridge_inspect(struct trust_bridge_frame *f, int request);
int trust_bridge_unsupported_op(const struct trust_bridge_frame *f);
void trust_bridge_error(struct trust_bridge_frame *f);
int trust_bridge_equal(const char *a, const char *b);
int64_t trust_bridge_now(void);
int trust_bridge_write_frame(int fd, struct trust_bridge_frame *f, int64_t deadline);
int trust_bridge_read_frame(int fd, struct trust_bridge_frame *f, int request, int64_t deadline);
int trust_bridge_credential(int fd, uint32_t *pid, int64_t deadline);
int trust_bridge_socket(const char *path, int64_t deadline);

/* A single daemon consumer accepts connections from several client workers. */
struct trust_replay_window { uint64_t max_id, seen; };
static inline int trust_accept_id(struct trust_replay_window *w, uint64_t id) {
    if (!id) return 0;
    if (id > w->max_id) {
        uint64_t advance = id - w->max_id;
        w->seen = advance >= 64 ? 1 : (w->seen << advance) | 1;
        w->max_id = id;
        return 1;
    }
    uint64_t age = w->max_id - id;
    if (age >= 64 || (w->seen & (UINT64_C(1) << age))) return 0;
    w->seen |= UINT64_C(1) << age;
    return 1;
}
void trust_bridge_close(int fd);
void trust_bridge_exit_group(int status);
int trust_bridge_parse_envelope(const mach_msg_header_t *h, uint32_t size, xw_envelope *e);
int trust_bridge_register_service(mach_port_name_t *out_service);
int trust_bridge_start_worker(void);
void trust_bridge_worker(void);

/* WebKit helpers (Networking) reach the broker through their UI process, so
 * the broker and daemon keep seeing one app PID and one request-ID sequence. */
int trust_bridge_listen(const char *path);
int trust_bridge_accept_peer(int server, uint32_t *pid);
int trust_bridge_write_auth(int fd, uint32_t pid, int64_t deadline);
int trust_bridge_start_proxy(void);
void trust_bridge_proxy(void);
const char *trust_bridge_helper_socket(void);
