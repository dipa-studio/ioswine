/* Included at the end of libsystem_kernel/src/ipc.c.
 * Activated strictly when IOSWINE_TRUST_SOCK is set to an absolute path.
 * When unset, g_trust_service remains 0 and normal IPC incurs zero overhead. */

#ifndef __APPLE__
/* Standalone IPC host tests link ipc.c without trust_bridge.c/xpcwire.c/svchost.c. */
#pragma weak trust_bridge_inspect
#pragma weak trust_bridge_unsupported_op
#pragma weak trust_bridge_log_reply
#pragma weak trust_bridge_error
#pragma weak trust_bridge_equal
#pragma weak trust_bridge_now
#pragma weak trust_bridge_write_frame
#pragma weak trust_bridge_read_frame
#pragma weak trust_bridge_credential
#pragma weak trust_bridge_socket
#pragma weak trust_bridge_close
#pragma weak trust_bridge_parse_envelope
#pragma weak trust_bridge_register_service
#pragma weak trust_bridge_start_worker
#pragma weak trust_bridge_listen
#pragma weak trust_bridge_accept_peer
#pragma weak trust_bridge_write_auth
#pragma weak trust_bridge_start_proxy
#pragma weak lsk_getenv
#endif
#ifndef __APPLE__
/* Defined by webkit_relay_api.c; absent from standalone IPC tests. */
#pragma weak webkit_relay_child_locked
#endif
int webkit_relay_child_locked(uint32_t pid);

extern const char *lsk_getenv(const char *name);
extern void *memset(void *, int, size_t);
void trust_bridge_log_reply(const struct trust_bridge_frame *f);

#ifndef TRUST_BRIDGE_EXCHANGE_MS
#define TRUST_BRIDGE_EXCHANGE_MS 20000
#endif

static mach_port_t g_trust_inbox;
static unsigned g_trust_pending;
static uint32_t g_trust_work_seq;
static unsigned g_trust_worker_index;
static uint64_t g_trust_request_id;
static const char *g_trust_sock_path;
enum { TRUST_BRIDGE_RECV_CAP = TRUST_BRIDGE_MAX + 512 };
static uint8_t (*g_trust_receivers)[TRUST_BRIDGE_RECV_CAP];

static struct trust_bridge_frame *trust_bridge_alloc(void) {
    void *p = sys_mmap(0, sizeof(struct trust_bridge_frame),
                       PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return (uintptr_t)p >= (uintptr_t)-4095 ? NULL : p;
}

static void trust_bridge_free(struct trust_bridge_frame *f) {
    if (f) sys_munmap(f, sizeof(*f));
}

static uint32_t trust_bridge_round(uint32_t n) {
    return (n + TRUST_BRIDGE_PAGE - 1) & ~(TRUST_BRIDGE_PAGE - 1);
}

static int trust_bridge_shape(const mach_msg_header_t *h, uint32_t size, xw_envelope *e) {
    if (size > TRUST_BRIDGE_MAX + 256 || trust_bridge_parse_envelope(h, size, e) ||
        e->size != size || e->payload_len < 20 || e->payload_len > TRUST_BRIDGE_MAX || !e->payload) {
        return 0;
    }
    if (e->body_is_ool && size != 44 + 12 * e->ndescs) return 0;
    for (unsigned i = 0; i < e->ndescs; ++i) {
        const xw_desc *d = &e->descs[i];
        if (!d->obj || d->obj > UINT32_MAX ||
            (d->disposition != MACH_MSG_TYPE_MOVE_SEND && d->disposition != MACH_MSG_TYPE_COPY_SEND)) {
            return 0;
        }
    }
    return 1;
}

static int trust_bridge_flatten(mach_msg_header_t *h, struct trust_bridge_frame *f, int request) {
    xw_envelope e;
    int ok = trust_bridge_shape(h, h->msgh_size, &e);
    if (ok) {
        uint32_t root_size;
        memcpy(&root_size, e.payload + 12, 4);
        ok = root_size <= e.payload_len - 16;
        f->cpx = ok ? 16 + root_size : 0;
        ok = ok && (f->cpx == e.payload_len || (e.body_is_ool && trust_bridge_round(f->cpx) == e.payload_len));
        f->msgid = h->msgh_id;
        f->ool = e.body_is_ool;
        f->count = e.ndescs;
        if (ok) {
            memcpy(f->bytes, e.payload, f->cpx);
            ok = trust_bridge_inspect(f, request);
        }
        uint32_t pos = f->cpx;
        for (unsigned i = 0; ok && i < e.ndescs; ++i) {
            struct ipc_mem_entry m;
            if (ipc_mem_entry_lookup((mach_port_t)e.descs[i].obj, &m)) {
                ok = 0;
                break;
            }
            uint32_t n = f->lengths[i];
            ok = (m.prot & PROT_READ) && n <= m.size && m.offset <= INT64_MAX - n &&
                 sys4(SYS_pread64, m.fd, f->bytes + pos, n, m.offset) == n;
            trust_bridge_close(m.fd);
            pos += n;
        }
    }
    if ((h->msgh_bits & MACH_MSGH_BITS_COMPLEX) && h->msgh_size >= 44) {
        uint8_t *d = (uint8_t *)h + 28;
        if (d[11] == MACH_MSG_OOL_DESCRIPTOR || d[11] == MACH_MSG_OOL_VOLATILE_DESCRIPTOR) d[8] = 1;
    }
    ipc_msg_destroy(h);
    return ok;
}

static int trust_bridge_materialize(struct trust_bridge_frame *f, mach_msg_header_t *h) {
    uint8_t *out = (uint8_t *)(h + 1);
    uint32_t ndesc = f->count + f->ool;
    if (ndesc) {
        memcpy(out, &ndesc, 4);
        out += 4;
    }
    uint64_t addr = 0;
    if (f->ool) {
        mach_msg_ool_descriptor_t d = {
            .deallocate = 1,
            .copy = 1,
            .type = MACH_MSG_OOL_DESCRIPTOR,
            .size = trust_bridge_round(f->cpx)
        };
        if (mach_vm_allocate(ipc_task_self(), &addr, d.size, 1) || !addr) return 0;
        memcpy((void *)(uintptr_t)addr, f->bytes, f->cpx);
        d.address = addr;
        memcpy(out, &d, sizeof(d));
        out += sizeof(d);
    }
    mach_port_t names[XW_MAX_DESCS] = {0};
    uint32_t pos = f->cpx;
    for (unsigned i = 0; i < f->count; ++i) {
        uint32_t n = f->lengths[i];
        struct ipc_mem_entry m = {
            .fd = (int)sys2(SYS_memfd_create, "trust-data", 1),
            .size = trust_bridge_round(n),
            .prot = PROT_READ
        };
        if (m.fd >= 0 && !sys2(SYS_ftruncate, m.fd, m.size) &&
            sys4(SYS_pwrite64, m.fd, f->bytes + pos, n, 0) == n) {
            names[i] = ipc_mem_entry_create(&m);
        }
        if (!names[i]) {
            trust_bridge_close(m.fd);
            while (i) ipc_port_deallocate(0, names[--i]);
            if (addr) mach_vm_deallocate(0, addr, trust_bridge_round(f->cpx));
            return 0;
        }
        mach_msg_port_descriptor_t d = {
            .name = names[i],
            .disposition = MACH_MSG_TYPE_PORT_SEND
        };
        memcpy(out, &d, sizeof(d));
        out += sizeof(d);
        pos += n;
    }
    if (!f->ool) memcpy(out, f->bytes, f->cpx);
    return 1;
}

static int trust_bridge_publish_locked(struct trust_bridge_frame *f, mach_msg_header_t h,
                                       uint32_t uid, uint32_t pid) {
    uint32_t size = sizeof(h) + (f->count || f->ool ? 4 : 0) + 12 * f->count + (f->ool ? 16 : f->cpx);
    struct ipc_port *dest = ipc_port_from_name(h.msgh_remote_port);
    int is_send_once = MACH_MSGH_BITS_REMOTE(h.msgh_bits) == MACH_MSG_TYPE_MOVE_SEND_ONCE;
    if (!dest || dest->kobject_kind || !dest->has_receive_right ||
        (!is_send_once && dest->msgcount >= dest->qlimit)) {
        return MACH_SEND_NO_BUFFER;
    }
    struct ipc_kmsg *scratch = kmsg_alloc(size);
    if (!scratch) return MACH_SEND_NO_BUFFER;
    memset(scratch->data, 0, size);
    h.msgh_size = size;
    h.msgh_id = f->msgid;
    memcpy(scratch->data, &h, sizeof(h));
    int kr = ipc_send_locked_opt((void *)scratch->data, size, MACH_SEND_MSG, 0);
    kmsg_free(scratch);
    if (!kr) {
        dest->queue_tail->trust_frame = f;
        dest->queue_tail->trust_uid = uid;
        dest->queue_tail->trust_pid = pid;
    }
    return kr;
}

static void trust_bridge_trailer(uint8_t *p, uint32_t size, const struct ipc_kmsg *k) {
    if (!k->trust_pid) return;
    uint32_t *w = (void *)p;
    if (size >= 20) w[3] = w[4] = k->trust_uid;
    if (size >= 52) {
        w[5] = w[6] = w[7] = w[8] = w[9] = k->trust_uid;
        w[10] = k->trust_pid;
        w[11] = 0;
        w[12] = 1;
    }
}

static int trust_bridge_check_send_locked(mach_msg_header_t *h, uint32_t size) {
    xw_envelope e;
    if (!trust_bridge_shape(h, size, &e)) return 0;
    if (e.body_is_ool && !ipc_range_mapped((uintptr_t)e.payload, e.payload_len)) return 0;
    for (unsigned i = 0; i < e.ndescs; ++i) {
        struct ipc_entry *entry = ipc_entry_lookup((mach_port_t)e.descs[i].obj);
        if (!entry || !(entry->type & MACH_PORT_TYPE_SEND) || !entry->port ||
            entry->port->kobject_kind != PORT_KOBJECT_MEM_ENTRY ||
            !(entry->port->mem.prot & PROT_READ)) {
            return 0;
        }
    }
    return 1;
}

static int trust_bridge_intercept_locked(mach_msg_header_t *h, uint32_t n,
                                         struct ipc_port *dest, int *kr) {
    if (!g_trust_service || dest->kobject_kind != PORT_KOBJECT_SVCHOST ||
        h->msgh_id == 0x77303074 ||
        (dest->svc_alias != g_trust_service && dest != ipc_port_from_name(g_trust_service))) {
        return 0;
    }
    if (!h->msgh_local_port) {
        *kr = 0;
        return 1; /* drop one-way analytics locally */
    }
    *kr = MACH_SEND_INVALID_REPLY;
    unsigned local = MACH_MSGH_BITS_LOCAL(h->msgh_bits);
    struct ipc_entry *reply = ipc_entry_lookup(h->msgh_local_port);
    if (!reply || !reply->port || reply->port->kobject_kind || !reply->port->has_receive_right ||
        (local != MACH_MSG_TYPE_MAKE_SEND_ONCE && local != MACH_MSG_TYPE_MOVE_SEND_ONCE) ||
        MACH_MSGH_BITS_REMOTE(h->msgh_bits) != MACH_MSG_TYPE_COPY_SEND) {
        return 1;
    }
    *kr = MACH_SEND_NO_BUFFER;
    if (g_trust_pending >= TRUST_BRIDGE_JOBS) return 1;
    struct ipc_kmsg *copy = kmsg_alloc(n <= TRUST_BRIDGE_MAX + 256 ? n : sizeof(*h));
    if (!copy) return 1;
    memcpy(copy->data, h, copy->size);
    mach_msg_header_t *m = (void *)copy->data;
    if (copy->size != n || !trust_bridge_check_send_locked(m, n)) {
        n = sizeof(*m); /* worker returns structured -4 service error */
        m->msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, local);
    }
    m->msgh_size = n;
    m->msgh_remote_port = g_trust_inbox;
    /* Reserve the worker's response storage before consuming any rights.
     * If allocation fails the sender can retry MACH_SEND_NO_BUFFER. */
    struct trust_bridge_frame *frame = trust_bridge_alloc();
    if (!frame) { kmsg_free(copy); return 1; }
    frame->deadline = trust_bridge_now() + TRUST_BRIDGE_EXCHANGE_MS;
    frame->id = ++g_trust_request_id;
    *kr = ipc_send_locked_opt(m, n, MACH_SEND_MSG, 0);
    if (*kr) trust_bridge_free(frame);
    else {
        ipc_port_from_name(g_trust_inbox)->queue_tail->trust_frame = frame;
        ++g_trust_pending;
        __atomic_add_fetch(&g_trust_work_seq, 1, __ATOMIC_RELEASE);
        sys3(SYS_futex, &g_trust_work_seq, FUTEX_WAKE_PRIVATE, 1);
    }
    kmsg_free(copy);
    return 1;
}

static int trust_bridge_exchange(struct trust_bridge_frame *f, uint32_t *daemon_pid, int64_t end) {
    uint64_t id = f->id;
    int fd = trust_bridge_socket(g_trust_sock_path, end);
    if (fd < 0) return 0;
    int ok = trust_bridge_write_frame(fd, f, end) &&
             trust_bridge_credential(fd, daemon_pid, end) &&
             trust_bridge_read_frame(fd, f, 0, end) && f->id == id;
    trust_bridge_close(fd);
    return ok;
}

static int trust_bridge_finish_locked(struct ipc_port *p, uint32_t gen,
                                      struct trust_bridge_frame *f, uint32_t daemon_pid) {
    if (!p || !p->in_use || p->gen != gen || !p->has_receive_right || p->kobject_kind) return 0;
    mach_port_t once = ipc_right_copyout(p, MACH_MSG_TYPE_PORT_SEND_ONCE);
    if (!once) return 0;
    mach_msg_header_t h = {
        .msgh_bits = MACH_MSG_TYPE_MOVE_SEND_ONCE,
        .msgh_remote_port = once
    };
    if (!trust_bridge_publish_locked(f, h, 282, daemon_pid)) return 1;
    ipc_entry_free(ipc_entry_lookup(once));
    return 0;
}

void trust_bridge_worker(void) {
    unsigned index = __atomic_fetch_add(&g_trust_worker_index, 1, __ATOMIC_RELAXED);
    uint8_t *recv = g_trust_receivers[index];
    for (;;) {
        ipc_lock();
        struct ipc_kmsg *k;
        while (!(k = ipc_port_from_name(g_trust_inbox)->queue_head)) {
            uint32_t g = __atomic_load_n(&g_trust_work_seq, __ATOMIC_ACQUIRE);
            ipc_unlock();
            sys4(SYS_futex, &g_trust_work_seq, FUTEX_WAIT_PRIVATE, g, 0);
            ipc_lock();
        }
        struct trust_bridge_frame *f = k->trust_frame;
        k->trust_frame = NULL; /* receive the original request, not a broker reply */
        struct ipc_port *p = k->reply_port;
        uint32_t gen = k->reply_gen;
        if (f) {
            k->reply_port = NULL;
            k->reply_type = 0;
        }
        int kr = ipc_rcv_locked(recv, MACH_RCV_MSG | MACH_RCV_TIMEOUT,
                                TRUST_BRIDGE_RECV_CAP, g_trust_inbox, 0);
        ipc_unlock();
        if (!f) { /* Message not submitted through the service interceptor. */
            if (!kr) ipc_msg_destroy(recv);
            continue;
        }
        uint32_t pid = 0;
        int ok = !kr && trust_bridge_flatten((void *)recv, f, 1);
        int unsupported = 0;
        if (ok) {
            ok = trust_bridge_now() < f->deadline && trust_bridge_exchange(f, &pid, f->deadline);
            if (ok) trust_bridge_log_reply(f);
        } else {
            unsupported = !kr && trust_bridge_unsupported_op(f);
            ok = 0;
        }
        if (!ok) {
            pid = 0;
            trust_bridge_error(f);
        }
        ipc_lock();
        int delivered = trust_bridge_finish_locked(p, gen, f, pid);
        if (!delivered) {
            trust_bridge_free(f);
            if (p && p->in_use && p->gen == gen && p->has_receive_right && !p->kobject_kind) {
                ipc_send_once_notify_port_locked(p);
                ipc_notify_all();
            } else if (p && p->in_use && p->sorights &&
                       (p->gen == gen || (p->gen == gen + 1 && !p->has_receive_right))) {
                --p->sorights;
            }
        }
        --g_trust_pending;
        ipc_unlock();
        ipc_print_str(delivered && ok ? "[trust-bridge] daemon reply delivered\n" :
                      delivered && unsupported ? "[trust-bridge] unsupported operation rejected locally\n" :
                      delivered ? "[trust-bridge] local service error\n" :
                      "[trust-bridge] reply right lost\n");
    }
}

static int g_trust_proxy_fd = -1;
static char g_trust_proxy_path[108];

const char *trust_bridge_helper_socket(void) {
    return __atomic_load_n(&g_trust_proxy_fd, __ATOMIC_ACQUIRE) >= 0 ? g_trust_proxy_path : NULL;
}

/* One request per connection, served in order: TB81 from a live WebKit
 * helper of this process, re-sequenced into this process's request-ID
 * space, exchanged with the broker, answered with the broker's TPI1 PID
 * and the helper's original ID. Any other peer is closed unanswered. */
void trust_bridge_proxy(void) {
    struct trust_bridge_frame *f = trust_bridge_alloc();
    if (!f) return;
    for (;;) {
        uint32_t pid = 0, daemon_pid = 0;
        int fd = trust_bridge_accept_peer(g_trust_proxy_fd, &pid);
        if (fd < 0) {
            if (fd == -4 || fd == -13 || fd == -103 || fd == -11) continue;
            struct { long sec, nsec; } ts = {0, 50000000};
            uint32_t idle = 0;
            sys4(SYS_futex, &idle, FUTEX_WAIT_PRIVATE, 0, &ts); /* back off */
            continue;
        }
        ipc_lock();
        int child = webkit_relay_child_locked(pid);
        ipc_unlock();
        int64_t end = trust_bridge_now() + TRUST_BRIDGE_EXCHANGE_MS;
        int ok = 0;
        if (child && trust_bridge_read_frame(fd, f, 1, end)) {
            uint64_t helper_id = f->id;
            ipc_lock();
            f->id = ++g_trust_request_id;
            ipc_unlock();
            ok = trust_bridge_exchange(f, &daemon_pid, end);
            f->id = helper_id;
            ok = ok && trust_bridge_write_auth(fd, daemon_pid, end) && trust_bridge_write_frame(fd, f, end);
        }
        trust_bridge_close(fd);
        ipc_print_str(!child ? "[trust-bridge] helper proxy rejected peer\n" :
                      ok ? "[trust-bridge] helper request relayed\n" : "[trust-bridge] helper request failed\n");
    }
}

static void trust_bridge_start_helper_proxy(void) {
    const char *helper = lsk_getenv("IOSWINE_WEBKIT_HELPER"), *child = lsk_getenv("IOSWINE_WEBKIT_CHILD_FD");
    const char *tmp = lsk_getenv("TMPDIR");
    if (!helper || helper[0] != '1' || helper[1] || child || !tmp || *tmp != '/') return;
#ifndef __APPLE__
    if (!trust_bridge_listen || !trust_bridge_start_proxy || !webkit_relay_child_locked) return;
#endif
    char *p = g_trust_proxy_path;
    unsigned n = 0, cap = sizeof(g_trust_proxy_path) - 32;
    while (tmp[n] && n < cap) { p[n] = tmp[n]; ++n; }
    if (tmp[n]) return;
    if (p[n - 1] != '/') p[n++] = '/';
    static const char stem[] = "ioswine-trust-";
    for (unsigned i = 0; stem[i]; ++i) p[n++] = stem[i];
    char digits[12];
    unsigned d = 0;
    for (unsigned long v = (unsigned long)sys0(SYS_getpid); v || !d; v /= 10) digits[d++] = (char)('0' + v % 10);
    while (d) p[n++] = digits[--d];
    p[n++] = '.'; p[n++] = 's'; p[n++] = 'o'; p[n++] = 'c'; p[n++] = 'k'; p[n] = 0;
    int fd = trust_bridge_listen(p);
    if (fd < 0) { p[0] = 0; return; }
    g_trust_proxy_fd = fd;
    if (!trust_bridge_start_proxy()) {
        trust_bridge_close(fd);
        __atomic_store_n(&g_trust_proxy_fd, -1, __ATOMIC_RELEASE);
        p[0] = 0;
        return;
    }
    ipc_print_str("[trust-bridge] helper proxy listening\n");
}

int trust_bridge_init(void) {
#ifndef __APPLE__
    if (!lsk_getenv || !trust_bridge_start_worker || !trust_bridge_register_service) {
        return KERN_SUCCESS;
    }
#endif
    const char *path = lsk_getenv("IOSWINE_TRUST_SOCK");
    if (!path || *path != '/' || g_trust_service) return KERN_SUCCESS;
    if (trust_bridge_equal(lsk_getenv("IOSWINE_TRUST_LAUNCH"), "declare")) return KERN_SUCCESS;
    if (g_ipc_trace ||
        ipc_port_allocate(0, MACH_PORT_RIGHT_RECEIVE, &g_trust_inbox) ||
        ipc_port_insert_right(0, g_trust_inbox, g_trust_inbox, MACH_MSG_TYPE_MAKE_SEND)) {
        return KERN_FAILURE;
    }
    mach_port_name_t svc = 0;
    size_t recv_size = TRUST_BRIDGE_WORKERS * sizeof(*g_trust_receivers);
    void *recv = sys_mmap(0, recv_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if ((uintptr_t)recv >= (uintptr_t)-4095) {
        ipc_port_destroy(0, g_trust_inbox);
        g_trust_inbox = 0;
        return KERN_RESOURCE_SHORTAGE;
    }
    int rc = trust_bridge_register_service(&svc);
    if (rc) {
        sys_munmap(recv, recv_size);
        ipc_port_destroy(0, g_trust_inbox);
        g_trust_inbox = 0;
        return rc;
    }
    g_trust_receivers = recv;
    g_trust_sock_path = path;
    ipc_lock();
    ipc_port_from_name(g_trust_inbox)->qlimit = TRUST_BRIDGE_JOBS;
    ipc_unlock();
    if (!trust_bridge_start_worker()) {
        sys_munmap(recv, recv_size);
        g_trust_receivers = NULL;
        g_trust_sock_path = NULL;
        ipc_port_destroy(0, g_trust_inbox);
        g_trust_inbox = 0;
        return KERN_FAILURE;
    }
    /* An existing worker remains usable if another thread cannot start. */
    for (unsigned i = 1; i < TRUST_BRIDGE_WORKERS; ++i)
        if (!trust_bridge_start_worker()) break;
    ipc_lock();
    g_trust_service = svc;
    ipc_unlock();
    trust_bridge_start_helper_proxy();
    return KERN_SUCCESS;
}
