/* Host-only transport experiment. No registered service, policy decision or guest build.
 * Include IPC as the other lifetime fixtures do: admission and terminal ID claims
 * must be atomic with Mach right transfer, not protected by an unrelated mutex. */
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "trust_request.h"
#include "xpcwire.h"
#include "linux.h" /* host shim from the private build directory */
static int fail_kmsg_mmap;
static void *test_mmap(void *addr, size_t len, int prot, int flags, int fd, long off) {
    return fail_kmsg_mmap ? (void *)(intptr_t)-ENOMEM : sys_mmap(addr, len, prot, flags, fd, off);
}
#define sys_mmap test_mmap
#include "ipc.c"

enum { JOBS = 4, HEADER = sizeof(mach_msg_header_t), TRAILER = 8 };
typedef struct { mach_msg_header_t h; uint8_t body[TRUST_MAX_WIRE + TRAILER]; } message;
/* No port names, pointers or C struct layout need leave the broker. */
struct work { uint64_t id; uint32_t len; uint8_t body[TRUST_MAX_WIRE]; };
struct job {
    uint64_t id;
    int started;
    int cancelled;
    struct ipc_kmsg *request; /* owns bytes and one in-flight (port, epoch) reply right */
};
static struct job jobs[JOBS];
static mach_port_t inbox;
static uint64_t last_id;

/* Nonblocking ordinary Mach send to a test-private inbox. Its kmsg already
 * owns bytes and a generation-checked reply right. Only bounded inline messages
 * may enter it; OOL can unlock inside ipc.c. The broker is the only consumer. */
static int admit_locked(message *m, uint32_t size, uint64_t *id) {
    *id = 0;
    if (size < HEADER + 8) return MACH_SEND_MSG_TOO_SMALL;
    if (size > HEADER + TRUST_MAX_WIRE) return MACH_SEND_NO_BUFFER;
    if (m->h.msgh_size != size) return MACH_SEND_INVALID_HEADER;
    uint32_t local = MACH_MSGH_BITS_LOCAL(m->h.msgh_bits);
    if (m->h.msgh_remote_port != inbox || m->h.msgh_id != XW_MSGH_ID_XPC ||
        m->h.msgh_voucher_port || m->h.msgh_bits != MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, local) ||
        (local != MACH_MSG_TYPE_MAKE_SEND_ONCE && local != MACH_MSG_TYPE_MOVE_SEND_ONCE))
        return MACH_SEND_INVALID_HEADER;
    struct ipc_entry *e = ipc_entry_lookup(m->h.msgh_local_port);
    if (!e || !e->port || !e->port->has_receive_right || e->port->kobject_kind != PORT_KOBJECT_NONE ||
        e->port == ipc_port_from_name(inbox) ||
        (local == MACH_MSG_TYPE_MAKE_SEND_ONCE && !(e->type & MACH_PORT_TYPE_RECEIVE)) ||
        (local == MACH_MSG_TYPE_MOVE_SEND_ONCE && e->type != MACH_PORT_TYPE_SEND_ONCE))
        return MACH_SEND_INVALID_REPLY;
    unsigned i = 0;
    while (i < JOBS && jobs[i].id) ++i;
    if (i == JOBS || last_id == UINT64_MAX) return MACH_SEND_NO_BUFFER;
    int kr = ipc_send_locked(&m->h, size, MACH_SEND_MSG);
    if (kr) return kr;
    jobs[i].request = ipc_port_from_name(inbox)->queue_tail;
    assert(jobs[i].request->reply_type == MACH_MSG_TYPE_PORT_SEND_ONCE);
    *id = jobs[i].id = ++last_id;
    return MACH_MSG_SUCCESS;
}

static int submit(message *m, uint32_t size, uint64_t *id) {
    ipc_lock();
    int kr = admit_locked(m, size, id);
    ipc_unlock(); /* wake/knote deferred by the real send; no helper I/O here */
    return kr;
}

static void detach_request(struct ipc_kmsg *k) {
    struct ipc_port *p = ipc_port_from_name(inbox);
    struct ipc_kmsg *prev = NULL;
    for (struct ipc_kmsg *node = p->queue_head; node != k; node = node->next) {
        assert(node);
        prev = node;
    }
    if (prev) prev->next = k->next;
    else p->queue_head = k->next;
    if (p->queue_tail == k) p->queue_tail = prev;
    k->next = NULL;
    --p->msgcount;
}

/* One worker copy independent of both Mach buffers. Use the actual IPC futex
 * generation as a level-triggered wake, even if a deferred knote was coalesced. */
static void take_work(struct work *w) {
    ipc_lock();
    for (;;) {
        struct ipc_kmsg *head = ipc_port_from_name(inbox)->queue_head;
        for (unsigned i = 0; i < JOBS; ++i) {
            if (!head || jobs[i].request != head) continue;
            detach_request(head);
            jobs[i].started = 1;
            w->id = jobs[i].id;
            w->len = head->size - HEADER;
            memcpy(w->body, head->data + HEADER, w->len);
            ipc_unlock();
            return;
        }
        uint32_t gen = __atomic_load_n(&g_ipc_generation, __ATOMIC_SEQ_CST);
        ipc_unlock();
        sys4(SYS_futex, (long)&g_ipc_generation, FUTEX_WAIT_PRIVATE, gen, 0);
        ipc_lock();
    }
}

enum completion { DELIVERED, STALE_ID, DEAD_REPLY, BAD_LENGTH, RETRY };

/* Turn the in-flight right into a namespace entry only during this locked
 * transaction. No index or name (even with its 8-bit generation) survives it.
 * On allocation failure the kmsg retains the right; on success MOVE consumes it. */
static enum completion deliver_locked(struct ipc_kmsg *k, message *response, uint32_t len, int cancel) {
    struct ipc_port *p = k->reply_port;
    if (!p->in_use || p->gen != k->reply_gen) {
        return DEAD_REPLY;
    }
    if (p->kobject_kind != PORT_KOBJECT_NONE) {
        if (p->sorights) --p->sorights;
        return DEAD_REPLY; /* w00t can reclassify an ordinary port; never dispatch to a kobject */
    }
    if (!p->has_receive_right) return RETRY; /* live receive right in transit */
    if (p->msgcount >= JOBS) return RETRY; /* the normal send path doesn't enforce qlimit */
    if (cancel) {
        uint32_t before = p->msgcount;
        ipc_send_once_notify_port_locked(p);
        if (p->msgcount == before) {
            p->sorights++; /* restore the broker's right for retry on allocation failure */
            return RETRY;
        }
        ipc_notify_all();
        return DELIVERED;
    }
    mach_port_t once = ipc_right_copyout(p, MACH_MSG_TYPE_PORT_SEND_ONCE);
    if (!once) return RETRY;
    response->h = (mach_msg_header_t){.msgh_remote_port = once, .msgh_bits = MACH_MSG_TYPE_MOVE_SEND_ONCE,
        .msgh_id = XW_MSGH_ID_XPC_REPLY, .msgh_size = HEADER + len};
    int kr = ipc_send_locked(&response->h, response->h.msgh_size, MACH_SEND_MSG);
    if (kr == MACH_MSG_SUCCESS) return DELIVERED;
    assert(kr == MACH_SEND_NO_BUFFER); /* bounded inline, same lock, no rights consumed */
    ipc_entry_free(ipc_entry_lookup(once));
    return RETRY;
}

/* The caller owns and bounds the serialized body. Build and check it outside
 * ipc_lock. Only the broker constructs the Mach header. Cancel is a terminal
 * transport failure; a waiting live receiver still gets a message. */
static enum completion finish(uint64_t id, message *response, uint32_t len, int cancel) {
    if (!cancel && (len < 8 || len > TRUST_MAX_WIRE)) return BAD_LENGTH;
    ipc_lock();
    struct job *j = NULL;
    for (unsigned i = 0; i < JOBS; ++i) {
        if (id && jobs[i].id == id && (jobs[i].started || cancel)) j = &jobs[i];
    }
    if (!j) { ipc_unlock(); return STALE_ID; }
    if (cancel && !j->started) {
        detach_request(j->request);
        j->started = 1; /* canceled before dispatch; never expose its bytes to the helper */
    }
    if (cancel) j->cancelled = 1; /* sticky through backpressure/notification allocation failure */
    if (j->cancelled && !cancel) { ipc_unlock(); return STALE_ID; }
    enum completion outcome = deliver_locked(j->request, response, len, cancel);
    if (outcome != RETRY) {
        j->request->reply_port = NULL; /* deliver_locked already disposed of the right */
        kmsg_free(j->request);
        *j = (struct job){0};
    }
    ipc_unlock();
    return outcome;
}

/* Host fixture scaffolding. Unrelated services, VM and audit identities play
 * no part in this path. A descriptor reaching VM is a test failure. */
#define UNUSED_SERVICE(f) int f(const mach_msg_header_t *h, uint32_t n, uint8_t *b, uint32_t c, uint32_t *l) \
    { (void)h; (void)n; (void)b; (void)c; (void)l; abort(); }
UNUSED_SERVICE(launchd_process_msg)
UNUSED_SERVICE(svchost_process_msg)
UNUSED_SERVICE(bks_display_process_msg)
UNUSED_SERVICE(iokit_process_msg)
UNUSED_SERVICE(hidsys_process_msg)
UNUSED_SERVICE(notifyd_process_msg)
int hidsys_is_enabled(void) { return 0; }
void fakeboard_note_w00t(uint32_t s, uint32_t e) { (void)s; (void)e; abort(); }
int fakeboard_next_callout(uint8_t *b, uint32_t cap, uint32_t *n, uint32_t *id) {
    (void)b; (void)cap; (void)n; (void)id; return 0;
}
void snapshot_init(void) {}
void carender_init(void) {}
uint64_t _mach_absolute_time(void) {
    struct timespec ts;
    assert(!clock_gettime(CLOCK_MONOTONIC, &ts));
    return (uint64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}
int _mach_timebase_info(uint32_t *info) { info[0] = info[1] = 1; return 0; }
int _mach_vm_allocate(uint32_t task, uint64_t *addr, uint64_t n, int flags) {
    (void)task; (void)addr; (void)n; (void)flags; abort();
}
int _mach_vm_deallocate(uint32_t task, uint64_t addr, uint64_t n) {
    (void)task; (void)addr; (void)n; abort();
}

static mach_port_t new_receiver(void) {
    mach_port_t p;
    assert(ipc_port_allocate(0, MACH_PORT_RIGHT_RECEIVE, &p) == KERN_SUCCESS);
    return p;
}
static unsigned sorights(mach_port_t p) {
    mach_port_status_t status;
    uint32_t n = sizeof(status) / sizeof(uint32_t);
    assert(!ipc_port_get_attributes(0, p, MACH_PORT_RECEIVE_STATUS, &status, &n));
    return status.mps_sorights;
}
static mach_port_t make_once(mach_port_t r) {
    mach_port_t once;
    int disp;
    assert(!ipc_port_extract_right(0, r, MACH_MSG_TYPE_MAKE_SEND_ONCE, &once, &disp));
    assert(once != r && disp == MACH_MSG_TYPE_PORT_SEND_ONCE);
    return once;
}
static void request(message *m, mach_port_t reply, unsigned disp) {
    static const uint8_t blob[2048] = {0x55, 0xa3}; /* synthetic opaque input, not a certificate */
    xw_builder b;
    assert(!xw_builder_init(&b, m->body, TRUST_MAX_WIRE) && !xw_dict_begin(&b));
    assert(!xw_dict_add_uint64(&b, "operation", 8) && !xw_dict_add_array_begin(&b, "certificates"));
    assert(!xw_add_data(&b, blob, sizeof(blob)) && !xw_array_end(&b) && !xw_dict_end(&b));
    m->h = (mach_msg_header_t){.msgh_size = HEADER + b.len, .msgh_remote_port = inbox, .msgh_local_port = reply,
        .msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, disp), .msgh_id = XW_MSGH_ID_XPC};
}
static uint64_t submit_ok(message *m) {
    uint64_t id;
    assert(!submit(m, m->h.msgh_size, &id) && id);
    return id;
}
static int receive(mach_port_t port, message *m, size_t cap, uint32_t opts) {
    return ipc_msg(m, MACH_RCV_MSG | MACH_RCV_TIMEOUT | opts, 0, cap, port, 0, 0, NULL, 0);
}

/* The only CPX reply in the experiment is an unimplemented CFError. A
 * non-semantic test-only field exercises a large message without inventing a
 * DER chain, error userinfo or trust result. */
static uint32_t error_body(message *m, uint32_t padding) {
    static const uint8_t bytes[TRUST_MAX_WIRE] = {0xa7};
    xw_builder b;
    assert(!xw_builder_init(&b, m->body, TRUST_MAX_WIRE) && !xw_dict_begin(&b));
    assert(!xw_dict_add_dict_begin(&b, "error") && !xw_dict_add_string(&b, "domain", "NSOSStatusErrorDomain"));
    assert(!xw_dict_add_int64(&b, "code", -4) && !xw_dict_end(&b));
    assert(!xw_dict_add_data(&b, "transport_fixture", bytes, padding) && !xw_dict_end(&b));
    return b.len;
}

/* An inherited anonymous Unix seqpacket channel, one outstanding job on this
 * fixture channel. The versioned header is four tag bytes and a big-endian ID;
 * packet extent supplies length. The only allowed helper result is 'unsupported'.
 * Child receives no Mach name, guest pointer, authority or reply envelope. */
enum peer_behavior { UNSUPPORTED, WRONG_ID, EXTRA_BYTE, DISCONNECT };
enum { PREFIX = 12 };
static void packet_prefix(uint8_t *buf, const char *tag, uint64_t id) {
    memcpy(buf, tag, 4);
    for (unsigned i = 0; i < 8; ++i) buf[4+i] = (uint8_t)(id >> (56-8*i));
}
static void peer(int fd, enum peer_behavior behavior) {
    uint8_t packet[PREFIX + TRUST_MAX_WIRE];
    ssize_t n = recv(fd, packet, sizeof(packet), MSG_TRUNC);
    assert(n > PREFIX && (size_t)n <= sizeof(packet) && !memcmp(packet, "TAQ1", 4));
    xw_reader r;
    xw_value v, cert;
    assert(!xw_reader_init(&r, packet + PREFIX, n - PREFIX, NULL, 0));
    assert(!xw_dict_find(&r, "operation", &v) && v.type == XW_TYPE_UINT64 && v.u64 == 8);
    assert(!xw_dict_find(&r, "certificates", &v) && !xw_array_at_v(&v, 0, &cert));
    assert(cert.type == XW_TYPE_DATA && cert.len == 2048 && cert.ptr[1] == 0xa3);
    if (behavior == DISCONNECT) return;
    memcpy(packet, "TAU1", 4);
    if (behavior == WRONG_ID) packet[11] ^= 1;
    size_t size = PREFIX + (behavior == EXTRA_BYTE);
    assert(send(fd, packet, size, MSG_NOSIGNAL) == (ssize_t)size);
}

static void subprocess(enum peer_behavior behavior) {
    int fd[2];
    assert(!socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, fd));
    pid_t child = fork();
    assert(child >= 0);
    if (!child) { close(fd[0]); peer(fd[1], behavior); close(fd[1]); _exit(0); }
    close(fd[1]);
    mach_port_t reply = new_receiver();
    message m;
    request(&m, reply, MACH_MSG_TYPE_MAKE_SEND_ONCE);
    uint64_t id = submit_ok(&m);
    memset(&m, 0xaf, sizeof(m));
    struct work w;
    take_work(&w);
    uint8_t tag[PREFIX], expected[PREFIX];
    packet_prefix(tag, "TAQ1", w.id);
    struct iovec iov[] = {{tag, PREFIX}, {w.body, w.len}};
    struct msghdr hdr = {.msg_iov = iov, .msg_iovlen = 2};
    assert(sendmsg(fd[0], &hdr, MSG_NOSIGNAL) == (ssize_t)(PREFIX + w.len));
    ssize_t n = recv(fd[0], tag, sizeof(tag), MSG_TRUNC);
    close(fd[0]);
    int status;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    packet_prefix(expected, "TAU1", id);
    if (n == PREFIX && !memcmp(tag, expected, PREFIX)) {
        assert(behavior == UNSUPPORTED);
        uint32_t len = error_body(&m, 4096);
        assert(finish(id, &m, len, 0) == DELIVERED);
    } else {
        assert(behavior != UNSUPPORTED);
        /* Terminate the locally outstanding ID, never a number supplied by the peer. */
        assert(finish(id, NULL, 0, 1) == DELIVERED);
    }
    assert(!receive(reply, &m, sizeof(m), 0) && !sorights(reply));
    assert(m.h.msgh_id == (behavior == UNSUPPORTED ? XW_MSGH_ID_XPC_REPLY : MACH_NOTIFY_SEND_ONCE));
    assert(receive(reply, &m, sizeof(m), 0) == MACH_RCV_TIMED_OUT);
}

static pthread_barrier_t gate;
static void rendezvous(void) {
    int ret = pthread_barrier_wait(&gate);
    assert(ret == 0 || ret == PTHREAD_BARRIER_SERIAL_THREAD);
}
static void *slow_helper(void *arg) {
    struct work *w = arg;
    take_work(w);
    rendezvous(); /* the request is now in helper-owned storage */
    rendezvous(); /* test owns the gate; slow work does not hold ipc_lock */
    xw_reader r;
    xw_value op;
    assert(!xw_reader_init(&r, w->body, w->len, NULL, 0));
    assert(!xw_dict_find(&r, "operation", &op) && op.type == XW_TYPE_UINT64 && op.u64 == 8);
    return NULL;
}
struct contender { uint64_t id; enum completion outcome; int cancel; };
static void *race_finish(void *arg) {
    struct contender *c = arg;
    message out;
    uint32_t len = error_body(&out, 4096);
    rendezvous();
    c->outcome = finish(c->id, &out, len, c->cancel);
    return NULL;
}
static unsigned hook_count;
static mach_port_t watch;
static void hook(mach_port_t port, uint32_t size) {
    if (port == watch) {
        /* Reacquire the same real IPC mutex. This deadlocks if called locked. */
        assert(ipc_port_peek_size(port) == size);
        hook_count++;
    }
}

static void contention(int cancel_races_completion) {
    message m;
    struct work w;
    pthread_t helper, contenders[2];
    watch = new_receiver();
    request(&m, watch, MACH_MSG_TYPE_MAKE_SEND_ONCE);
    assert(!pthread_create(&helper, NULL, slow_helper, &w));
    uint64_t id = submit_ok(&m);
    memset(&m, 0xbc, sizeof(m));
    rendezvous();
    assert(w.id == id && sorights(watch) == 1);
    mach_port_t unrelated = new_receiver();
    m.h = (mach_msg_header_t){.msgh_bits = MACH_MSG_TYPE_MAKE_SEND, .msgh_remote_port = unrelated, .msgh_id = 42};
    assert(!ipc_msg(&m, MACH_SEND_MSG, HEADER, 0, 0, 0, 0, NULL, 0));
    assert(!receive(unrelated, &m, sizeof(m), 0) && m.h.msgh_id == 42);
    rendezvous();
    assert(!pthread_join(helper, NULL));
    struct contender c[2] = {{.id = id}, {.id = id, .cancel = cancel_races_completion}};
    unsigned before = hook_count;
    for (int i = 0; i < 2; i++) assert(!pthread_create(&contenders[i], NULL, race_finish, &c[i]));
    for (int i = 0; i < 2; i++) assert(!pthread_join(contenders[i], NULL));
    assert((c[0].outcome == DELIVERED && c[1].outcome == STALE_ID) ||
           (c[1].outcome == DELIVERED && c[0].outcome == STALE_ID));
    assert(hook_count == before + 1 && !sorights(watch));
    if (c[1].cancel && c[1].outcome == DELIVERED) {
        assert(!receive(watch, &m, sizeof(m), 0) && m.h.msgh_id == MACH_NOTIFY_SEND_ONCE);
    } else {
        assert(receive(watch, &m, 1024, MACH_RCV_LARGE) == MACH_RCV_TOO_LARGE);
        assert(m.h.msgh_size > 4096 && !receive(watch, &m, sizeof(m), 0));
        assert(m.h.msgh_id == XW_MSGH_ID_XPC_REPLY && m.h.msgh_local_port == watch && !m.h.msgh_remote_port);
        xw_reader r;
        xw_value value, error;
        assert(!xw_reader_init(&r, m.body, m.h.msgh_size - HEADER, NULL, 0));
        assert(!xw_dict_find(&r, "transport_fixture", &value) && value.len == 4096 && value.ptr[0] == 0xa7);
        assert(!xw_dict_find(&r, "error", &error) && !xw_dict_find_v(&error, "code", &value) && value.i64 == -4);
        assert(xw_dict_find(&r, "result", &value) == XW_ERR_NOT_FOUND);
    }
    assert(receive(watch, &m, sizeof(m), 0) == MACH_RCV_TIMED_OUT);
    watch = 0;
}

static void cancellation_and_death(void) {
    message m;
    struct work old, newer;
    mach_port_t r = new_receiver(), moved = make_once(r);
    request(&m, moved, MACH_MSG_TYPE_MOVE_SEND_ONCE);
    uint64_t id = submit_ok(&m);
    int type;
    assert(ipc_port_type(0, moved, &type) == KERN_INVALID_NAME && sorights(r) == 1);
    take_work(&old);
    request(&m, r, MACH_MSG_TYPE_MAKE_SEND_ONCE);
    uint64_t queued = submit_ok(&m);
    assert(sorights(r) == 2);
    assert(finish(queued, &m, 0, 1) == DELIVERED && sorights(r) == 1);
    assert(finish(id, &m, 0, 1) == DELIVERED && !sorights(r));
    for (int i = 0; i < 2; ++i) assert(!receive(r, &m, sizeof(m), 0) && m.h.msgh_id == MACH_NOTIFY_SEND_ONCE);
    request(&m, r, MACH_MSG_TYPE_MAKE_SEND_ONCE);
    uint64_t active = submit_ok(&m);
    take_work(&newer);
    assert(old.id == id && newer.id == active && active != id);
    xw_reader rd;
    xw_value certs, cert;
    assert(!xw_reader_init(&rd, old.body, old.len, NULL, 0));
    assert(!xw_dict_find(&rd, "certificates", &certs) && !xw_array_at_v(&certs, 0, &cert));
    assert(cert.len == 2048 && cert.ptr[1] == 0xa3); /* helper read after cancellation and slot reuse */
    assert(finish(old.id, &m, 12, 0) == STALE_ID && sorights(r) == 1);
    struct ipc_port *old_port = ipc_port_from_name(r);
    uint32_t old_gen = old_port->gen;
    assert(!ipc_port_destroy(0, r));
    assert(!ipc_port_allocate_name(0, MACH_PORT_RIGHT_RECEIVE, r)); /* identical numeric name */
    assert(ipc_port_from_name(r) == old_port && old_port->gen != old_gen);
    assert(finish(active, &m, 12, 0) == DEAD_REPLY);
    assert(!old_port->sorights && !sorights(r) && receive(r, &m, sizeof(m), 0) == MACH_RCV_TIMED_OUT);
    assert(finish(active, &m, 12, 0) == STALE_ID);
}

static void moved_receiver(void) {
    message m;
    struct work w;
    mach_port_t reply = new_receiver(), relay = new_receiver();
    request(&m, reply, MACH_MSG_TYPE_MAKE_SEND_ONCE);
    uint64_t id = submit_ok(&m);
    take_work(&w);
    struct { mach_msg_base_t base; mach_msg_port_descriptor_t port; } transfer = {
        .base = {{.msgh_bits = MACH_MSGH_BITS_COMPLEX | MACH_MSG_TYPE_MAKE_SEND, .msgh_remote_port = relay}, {1}},
        .port = {.name = reply, .disposition = MACH_MSG_TYPE_MOVE_RECEIVE},
    };
    assert(!ipc_msg(&transfer, MACH_SEND_MSG, sizeof(transfer), 0, 0, 0, 0, NULL, 0));
    assert(!ipc_port_allocate_name(0, MACH_PORT_RIGHT_RECEIVE, reply)); /* old name now unrelated */
    assert(finish(id, &m, 12, 0) == RETRY);
    assert(!receive(relay, &m, sizeof(m), 0));
    memcpy(&transfer, &m, sizeof(transfer));
    mach_port_t receiver = transfer.port.name;
    assert(receiver != reply && sorights(receiver) == 1);
    uint32_t len = error_body(&m, 0);
    assert(finish(id, &m, len, 0) == DELIVERED && !sorights(receiver));
    assert(!receive(receiver, &m, sizeof(m), 0) && m.h.msgh_id == XW_MSGH_ID_XPC_REPLY);
    assert(receive(reply, &m, sizeof(m), 0) == MACH_RCV_TIMED_OUT);
}

static void limits(void) {
    message m;
    struct work w;
    mach_port_t r = new_receiver(), moved = make_once(r);
    request(&m, moved, MACH_MSG_TYPE_MOVE_SEND_ONCE);
    uint64_t invalid = 123;
    fail_kmsg_mmap = 1; /* normal request kmsg exceeds the 1024-byte pool slot */
    assert(submit(&m, m.h.msgh_size, &invalid) == MACH_SEND_NO_BUFFER && !invalid && sorights(r) == 1);
    fail_kmsg_mmap = 0;
    m.h.msgh_size = HEADER + TRUST_MAX_WIRE + 1;
    assert(submit(&m, m.h.msgh_size, &invalid) && !invalid);
    m.h.msgh_size--;
    m.h.msgh_bits |= MACH_MSGH_BITS_COMPLEX;
    assert(submit(&m, m.h.msgh_size, &invalid) == MACH_SEND_INVALID_HEADER && !invalid);
    request(&m, r, MACH_MSG_TYPE_MOVE_SEND_ONCE);
    assert(submit(&m, m.h.msgh_size, &invalid) == MACH_SEND_INVALID_REPLY);
    uint64_t ids[JOBS];
    request(&m, r, MACH_MSG_TYPE_MAKE_SEND_ONCE);
    for (unsigned i = 0; i < JOBS; ++i) ids[i] = submit_ok(&m);
    request(&m, moved, MACH_MSG_TYPE_MOVE_SEND_ONCE);
    assert(submit(&m, m.h.msgh_size, &invalid) == MACH_SEND_NO_BUFFER && !invalid && sorights(r) == JOBS + 1);
    for (unsigned i = 0; i < JOBS; ++i) {
        assert(finish(ids[i], &m, 0, 1) == DELIVERED);
        assert(!receive(r, &m, sizeof(m), 0) && m.h.msgh_id == MACH_NOTIFY_SEND_ONCE);
    }
    request(&m, moved, MACH_MSG_TYPE_MOVE_SEND_ONCE);
    m.h.msgh_size = HEADER + TRUST_MAX_WIRE;
    memset(m.body, 0xab, TRUST_MAX_WIRE); /* transport limit only: no parse or policy result */
    uint64_t id = submit_ok(&m);
    memset(m.body, 0x11, TRUST_MAX_WIRE);
    take_work(&w);
    assert(w.len == TRUST_MAX_WIRE && w.body[0] == 0xab && w.body[w.len - 1] == 0xab);
    assert(finish(id, &m, TRUST_MAX_WIRE + 1, 0) == BAD_LENGTH && sorights(r) == 1);
    assert(finish(id, &m, 0, 1) == DELIVERED && !sorights(r));
    assert(!receive(r, &m, sizeof(m), 0) && m.h.msgh_id == MACH_NOTIFY_SEND_ONCE);
}

static void id_exhaustion(void) {
    message m;
    mach_port_t r = new_receiver();
    request(&m, make_once(r), MACH_MSG_TYPE_MOVE_SEND_ONCE);
    last_id = UINT64_MAX - 1; /* no work outstanding; same process must not wrap */
    assert(submit_ok(&m) == UINT64_MAX);
    assert(finish(UINT64_MAX, NULL, 0, 1) == DELIVERED);
    request(&m, r, MACH_MSG_TYPE_MAKE_SEND_ONCE);
    uint64_t id;
    assert(submit(&m, m.h.msgh_size, &id) == MACH_SEND_NO_BUFFER && !id && !sorights(r));
}

static void delivery_failures(void) {
    message m;
    struct work w;
    mach_port_t r = new_receiver();
    request(&m, r, MACH_MSG_TYPE_MAKE_SEND_ONCE);
    uint64_t id = submit_ok(&m);
    take_work(&w);
    uint32_t len = error_body(&m, 4096);
    mach_port_t names[MAX_ENTRIES];
    unsigned n = 0;
    while (n < MAX_ENTRIES && !ipc_port_allocate(0, MACH_PORT_RIGHT_DEAD_NAME, &names[n])) ++n;
    assert(n && n < MAX_ENTRIES);
    assert(finish(id, &m, len, 0) == RETRY && sorights(r) == 1);
    /* Only one namespace slot is available. A failed send must release this
     * temporary alias while retaining the in-flight right for another attempt. */
    assert(!ipc_port_deallocate(0, names[--n]));
    fail_kmsg_mmap = 1;
    assert(finish(id, &m, len, 0) == RETRY && sorights(r) == 1);
    fail_kmsg_mmap = 0;
    assert(finish(id, &m, len, 0) == DELIVERED && !sorights(r));
    assert(!receive(r, &m, sizeof(m), 0) && m.h.msgh_id == XW_MSGH_ID_XPC_REPLY);
    while (n) assert(!ipc_port_deallocate(0, names[--n]));

    /* Fill the answer queue with unrelated traffic before cancel. Cancellation
     * owns the terminal transition even when the notification must be retried. */
    request(&m, r, MACH_MSG_TYPE_MAKE_SEND_ONCE);
    id = submit_ok(&m);
    take_work(&w);
    for (unsigned i = 0; i < JOBS; ++i) {
        m.h = (mach_msg_header_t){.msgh_remote_port = r, .msgh_bits = MACH_MSG_TYPE_MAKE_SEND, .msgh_id = 42};
        assert(!ipc_msg(&m, MACH_SEND_MSG, HEADER, 0, 0, 0, 0, NULL, 0));
    }
    assert(finish(id, &m, len, 0) == RETRY && finish(id, NULL, 0, 1) == RETRY);
    assert(!receive(r, &m, sizeof(m), 0) && m.h.msgh_id == 42);
    assert(finish(id, &m, len, 0) == STALE_ID && sorights(r) == 1);
    assert(finish(id, NULL, 0, 1) == DELIVERED && !sorights(r));
    for (unsigned i = 1; i < JOBS; ++i) assert(!receive(r, &m, sizeof(m), 0) && m.h.msgh_id == 42);
    assert(!receive(r, &m, sizeof(m), 0) && m.h.msgh_id == MACH_NOTIFY_SEND_ONCE);
}

int main(void) {
    alarm(15);
    inbox = new_receiver();
    assert(!ipc_port_insert_right(0, inbox, inbox, MACH_MSG_TYPE_MAKE_SEND));
    ipc_set_enqueue_hook(hook);
    assert(!pthread_barrier_init(&gate, NULL, 2));
    for (int i = UNSUPPORTED; i <= DISCONNECT; ++i) subprocess(i);
    contention(0);
    contention(1);
    cancellation_and_death();
    moved_receiver();
    limits();
    delivery_failures();
    id_exhaustion();
    assert(!pthread_barrier_destroy(&gate));
    puts("trust async: helper subprocess, real MAKE/MOVE rights, independent IPC, cancellation, duplicate/dead receiver, allocation/backpressure retries and >4 KiB error reply passed");
    return 0;
}
