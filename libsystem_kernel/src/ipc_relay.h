/* Private to ipc.c: all state below is serialized by ipc_lock. Each issued
 * send right has an ingress socket owned by the receive port. SCM_RIGHTS can
 * delegate that endpoint directly to a third process. An ordinary send also
 * carries an identity socket: its kernel SO_COOKIE coalesces independently
 * acquired rights without trusting numeric names from another address space.
 * One-shot endpoints have no identity socket and accept only one message. */
#include "webkit_relay_api.h"
#ifndef __APPLE__
/* Most standalone host IPC fixtures do not link Linux transport or IOKit. */
#pragma weak relay_pair
#pragma weak relay_bootstrap_pair
#pragma weak relay_bootstrap_identity
#pragma weak relay_wait_send
#pragma weak relay_now_ns
#pragma weak relay_identity
#pragma weak relay_is_endpoint
#pragma weak relay_watch
#pragma weak relay_unwatch
#pragma weak relay_send
#pragma weak relay_recv
#pragma weak relay_cookie
#pragma weak relay_backing_info
#pragma weak iosurface_relay_export_locked
#pragma weak iosurface_relay_import_locked
#pragma weak webkit_relay_message_name
#pragma weak webkit_relay_tracing
#define RELAY_HAVE_SYMBOL(fn) ((fn) != NULL)
#else
#define RELAY_HAVE_SYMBOL(fn) 1
#endif

enum { R_NULL, R_SEND, R_ONCE, R_SURFACE, R_RECEIVE, R_MEM_ENTRY, R_SEMAPHORE };
enum { RELAY_MAGIC = 0x31524d49, RELAY_MAX_OOL = 64 * 1024 * 1024 };
_Static_assert(sizeof(struct iosurface_relay) == 152, "LP64 IOSurface relay record");
struct relay_mem_entry { uint64_t offset, size; int32_t prot; uint32_t reserved; };
_Static_assert(sizeof(struct relay_mem_entry) == 24, "LP64 mem_entry relay record");
struct relay_header { uint32_t magic, size, surfaces, mem_entries; };
struct relay_slot {
    struct ipc_port *port;
    uint32_t generation;
    uint32_t peer_pid;
    int fd;
    uint8_t input, once, paused;
};
static struct relay_slot g_relay_slots[MAX_PORTS];
static unsigned g_relay_slot_count;
int ipc_relay_active_locked(void) { return g_relay_slot_count != 0; }
int ipc_relay_has_peer_locked(uint32_t pid) {
    if (!pid || !g_relay_slot_count) return 0;
    for (unsigned i = 0; i < MAX_PORTS; ++i) {
        struct relay_slot *s = &g_relay_slots[i];
        if (s->port && s->input && s->peer_pid == pid) return 1;
    }
    return 0;
}

/* Relay sockets live in the guest's Linux fd table, but on Darwin they would
 * be Mach ports: a guest close()/dup2() of a stale or foreign fd number must
 * never tear down a connection (CoreIPC sees NO_SENDERS / dead name and the
 * WebContent helper exits 0). Bits are set/cleared under ipc_lock and read
 * lock-free by the guest close path. */
enum { RELAY_FD_BITS = 65536 };
static uint64_t g_relay_fd_owned[RELAY_FD_BITS / 64];
static void relay_fd_own(int fd, int own) {
    if (fd < 0 || fd >= RELAY_FD_BITS) return;
    uint64_t bit = UINT64_C(1) << (fd & 63);
    if (own) __atomic_or_fetch(&g_relay_fd_owned[fd >> 6], bit, __ATOMIC_RELEASE);
    else __atomic_and_fetch(&g_relay_fd_owned[fd >> 6], ~bit, __ATOMIC_RELEASE);
}
int ipc_relay_fd_owned(int fd) {
    return fd >= 0 && fd < RELAY_FD_BITS &&
           (__atomic_load_n(&g_relay_fd_owned[fd >> 6], __ATOMIC_ACQUIRE) >> (fd & 63) & 1);
}
static uint64_t relay_tag(struct relay_slot *s) {
    return (uint64_t)s->generation << 32 | (unsigned)(s - g_relay_slots);
}
static struct relay_slot *relay_add_locked(struct ipc_port *p, int fd, int input, int once) {
    for (unsigned i = 0; i < MAX_PORTS; ++i) {
        struct relay_slot *s = &g_relay_slots[i];
        if (s->port) continue;
        ++s->generation;
        if (!relay_watch(fd, relay_tag(s), input)) return NULL;
        s->port = p;
        s->peer_pid = 0;
        s->fd = fd;
        relay_fd_own(fd, 1);
        s->input = input;
        s->once = once;
        s->paused = 0;
        if (input) ++p->relay_exports;
        else p->relay_watch = i + 1;
        ++g_relay_slot_count;
        return s;
    }
    return NULL;
}
static void relay_remove_locked(struct relay_slot *s) {
    if (!s->paused) relay_unwatch(s->fd);
    relay_fd_own(s->fd, 0);
    sys1(SYS_close, s->fd);
    if (s->input) --s->port->relay_exports;
    else s->port->relay_watch = 0;
    s->port = NULL;
    s->peer_pid = 0;
    --g_relay_slot_count;
}
static void relay_port_died_locked(struct ipc_port *p) {
    if (p->relay_watch) relay_remove_locked(&g_relay_slots[p->relay_watch - 1]);
    if (p->relay_exports) {
        for (unsigned i = 0; i < MAX_PORTS; ++i)
            if (g_relay_slots[i].port == p) relay_remove_locked(&g_relay_slots[i]);
    }
    if (p->relay_identity_fd >= 0) { relay_fd_own(p->relay_identity_fd, 0); sys1(SYS_close, p->relay_identity_fd); }
    p->relay_identity_fd = -1;
    p->relay_cookie = 0;
}
static void relay_release_proxy_locked(struct ipc_port *p) {
    if (p->srights || p->sorights) return;
    relay_port_died_locked(p);
    p->in_use = 0;
    ++p->gen;
}
static void relay_end_ingress_locked(struct relay_slot *s, int delivered) {
    struct ipc_port *p = s->port;
    int once = s->once;
    relay_remove_locked(s);
    if (!once) ipc_release_send_locked(p);
    else if (delivered) --p->sorights;
    else ipc_send_once_notify_port_locked(p);
}
static void relay_queue_space_locked(struct ipc_port *p) {
    if (p->msgcount && p->msgcount >= p->qlimit) return;
    for (unsigned i = 0; i < MAX_PORTS; ++i) {
        struct relay_slot *s = &g_relay_slots[i];
        if (s->port != p || !s->paused) continue;
        ++s->generation;
        if (relay_watch(s->fd, relay_tag(s), 1)) s->paused = 0;
        else relay_end_ingress_locked(s, 0);
    }
}

kern_return_t ipc_relay_pair(int fds[2]) {
    if (!fds) return KERN_INVALID_ARGUMENT;
    return relay_bootstrap_pair(fds) ? KERN_SUCCESS : KERN_RESOURCE_SHORTAGE;
}
static int relay_bind_bootstrap(struct ipc_port *p, int fd, int child) {
    int watch_fd = (int)sys3(SYS_fcntl, fd, 1030 /* F_DUPFD_CLOEXEC */, 0);
    if (watch_fd < 0 || !relay_add_locked(p, watch_fd, child, 0)) {
        if (watch_fd >= 0) sys1(SYS_close, watch_fd);
        return KERN_RESOURCE_SHORTAGE;
    }
    p->relay_identity_fd = relay_bootstrap_identity(fd);
    relay_fd_own(p->relay_identity_fd, 1);
    if (p->relay_identity_fd < 0 || !(p->relay_cookie = relay_cookie(p->relay_identity_fd))) {
        relay_port_died_locked(p);
        return KERN_INVALID_ARGUMENT;
    }
    sys1(SYS_close, fd);
    return KERN_SUCCESS;
}
static int relay_attach_locked(int fd, mach_port_t *out, int child) {
    if (!out || !relay_is_endpoint(fd)) return KERN_INVALID_ARGUMENT;
    *out = MACH_PORT_NULL;
    struct ipc_port *p = ipc_port_new(child ? PORT_KOBJECT_NONE : IPC_PORT_REMOTE);
    mach_port_t name = 0;
    struct ipc_entry *e = p ? ipc_entry_new(&name) : NULL;
    int rc = e ? relay_bind_bootstrap(p, fd, child) : KERN_RESOURCE_SHORTAGE;
    if (rc) {
        if (e) ipc_entry_free(e);
        if (p) p->in_use = 0;
        return rc;
    }
    p->has_receive_right = child;
    p->srights = 1; /* parent's namespace right / child's kernel-held ingress */
    e->type = child ? MACH_PORT_TYPE_RECEIVE : MACH_PORT_TYPE_SEND;
    e->port = p;
    e->urefs = !child;
    *out = name;
    return KERN_SUCCESS;
}
static int relay_attach(int fd, mach_port_t *out, int child) {
    ipc_init();
    ipc_lock();
    int rc = relay_attach_locked(fd, out, child);
    ipc_unlock();
    return rc;
}
kern_return_t ipc_relay_parent(int fd, mach_port_t *send) { return relay_attach(fd, send, 0); }
kern_return_t ipc_relay_child(int fd, mach_port_t *receive) { return relay_attach(fd, receive, 1); }
/* libxpc constructs and guards its own anonymous listener. Bind the same
 * bootstrap ingress to that port without manufacturing a second receiver. */
kern_return_t ipc_relay_child_listener(int fd, mach_port_t listener) {
    ipc_init();
    ipc_lock();
    struct ipc_entry *e = ipc_entry_lookup(listener);
    struct ipc_port *p = e ? e->port : NULL;
    int rc = KERN_INVALID_RIGHT;
    if (p && (e->type & MACH_PORT_TYPE_RECEIVE) && p->kobject_kind == PORT_KOBJECT_NONE &&
        p->relay_identity_fd < 0 && !p->relay_exports && relay_is_endpoint(fd)) {
        rc = relay_bind_bootstrap(p, fd, 1);
        if (!rc) ipc_port_retain_send(p);
    }
    ipc_unlock();
    return rc;
}
kern_return_t ipc_relay_parent_locked(int fd, mach_port_t *send) { return relay_attach_locked(fd, send, 0); }

struct relay_move { mach_port_t name; unsigned disp; struct relay_slot *lease; };
struct relay_unmap { uint64_t address; uint32_t size; };
struct relay_tx {
    struct relay_fds fds;
    uint64_t close_mask;
    struct relay_move moves[RELAY_MAX_FDS + 1];
    struct relay_unmap unmap[RELAY_MAX_FDS];
    struct iosurface_relay surfaces[RELAY_MAX_FDS];
    struct relay_mem_entry mem_entries[RELAY_MAX_FDS];
    uint8_t extra_buf[RELAY_MAX_FDS * sizeof(struct iosurface_relay)];
    unsigned nmoves, nunmap, nsurfaces, nmems, ool_bytes;
};
/* Reused under ipc_lock, rather than charging the guest's thread stack. */
static struct relay_tx g_tx;
static void relay_add_fd(struct relay_tx *tx, int fd, int owned) {
    if (owned) tx->close_mask |= UINT64_C(1) << tx->fds.count;
    tx->fds.fd[tx->fds.count++] = fd;
}
static int relay_make_identity(struct ipc_port *p) {
    if (p->relay_identity_fd >= 0) return 1;
    int fd = relay_identity();
    if (fd < 0) return 0;
    p->relay_cookie = relay_cookie(fd);
    if (!p->relay_cookie) { sys1(SYS_close, fd); return 0; }
    p->relay_identity_fd = fd;
    relay_fd_own(fd, 1);
    return 1;
}
static int relay_export_right(struct relay_tx *tx, mach_port_t name, unsigned disp, uint32_t *kind, uint32_t *limit) {
    *kind = R_NULL;
    unsigned type = ipc_delivered_type(disp);
    int receive = type == MACH_MSG_TYPE_PORT_RECEIVE && limit;
    if (!receive && type != MACH_MSG_TYPE_PORT_SEND && type != MACH_MSG_TYPE_PORT_SEND_ONCE) return MACH_SEND_INVALID_TYPE;
    if (name == MACH_PORT_NULL || name == MACH_PORT_DEAD) return MACH_MSG_SUCCESS;
    struct ipc_port *p = ipc_port_from_name(name);
    if (!p) return MACH_SEND_INVALID_RIGHT;
    /* A libxpc check-in moves a new receive right while retaining a local
     * send right. Migrating a live queue, ingress leases or notification
     * state needs a different protocol. Reject them before changing rights. */
    if ((receive && (p->kobject_kind != PORT_KOBJECT_NONE || p->seqno || p->relay_exports || p->qlimit > MACH_PORT_QLIMIT_LARGE ||
                     p->sorights || p->pset_count || p->listener_gen ||
                     ipc_desc_load_port((uint8_t *)p->listener_token) || ipc_desc_load_port((uint8_t *)p->nsrequest))) ||
        (p->relay_watch && p->kobject_kind != IPC_PORT_REMOTE)) return MACH_SEND_INVALID_TYPE;
    int once = type == MACH_MSG_TYPE_PORT_SEND_ONCE;
    if (tx->fds.count == RELAY_MAX_FDS) return MACH_SEND_NO_BUFFER;
    struct relay_slot *lease = NULL;
    if (p->kobject_kind == PORT_KOBJECT_IOKIT) {
        int fd;
        if (once || !RELAY_HAVE_SYMBOL(iosurface_relay_export_locked) ||
            iosurface_relay_export_locked(p, &tx->surfaces[tx->nsurfaces], &fd) != 1) return MACH_SEND_INVALID_RIGHT;
        ++tx->nsurfaces;
        *kind = R_SURFACE;
        relay_add_fd(tx, fd, 0);
    } else if (p->kobject_kind == PORT_KOBJECT_MEM_ENTRY) {
        if (once || receive || p->mem.fd < 0 || !p->mem.size) return MACH_SEND_INVALID_RIGHT;
        if (tx->nmems == RELAY_MAX_FDS) return MACH_SEND_NO_BUFFER;
        tx->mem_entries[tx->nmems++] = (struct relay_mem_entry){
            .offset = p->mem.offset,
            .size = p->mem.size,
            .prot = (int32_t)p->mem.prot,
            .reserved = 0
        };
        *kind = R_MEM_ENTRY;
        relay_add_fd(tx, p->mem.fd, 0);
    } else if (p->kobject_kind == PORT_KOBJECT_SEMAPHORE) {
        if (once || receive || p->sem_fd < 0 || p->sem_terminated) return MACH_SEND_INVALID_RIGHT;
        *kind = R_SEMAPHORE;
        relay_add_fd(tx, p->sem_fd, 0);
    } else {
        if (p->kobject_kind != PORT_KOBJECT_NONE && p->kobject_kind != IPC_PORT_REMOTE) return MACH_SEND_INVALID_RIGHT;
        if (!once && tx->fds.count + 2 > RELAY_MAX_FDS) return MACH_SEND_NO_BUFFER;
        if (!once && !relay_make_identity(p)) return MACH_SEND_NO_BUFFER;
        *kind = receive ? R_RECEIVE : once ? R_ONCE : R_SEND;
        if (receive) *limit = p->qlimit;
        if (!once) relay_add_fd(tx, p->relay_identity_fd, 0);
        if (p->kobject_kind == IPC_PORT_REMOTE) {
            relay_add_fd(tx, g_relay_slots[p->relay_watch - 1].fd, 0);
        } else {
            int fds[2];
            if (!relay_pair(fds)) return MACH_SEND_NO_BUFFER;
            lease = relay_add_locked(p, fds[0], !receive, once);
            if (!lease) { sys1(SYS_close, fds[0]); sys1(SYS_close, fds[1]); return MACH_SEND_NO_BUFFER; }
            relay_add_fd(tx, fds[1], 1);
        }
    }
    tx->moves[tx->nmoves++] = (struct relay_move){name, disp, lease};
    return MACH_MSG_SUCCESS;
}
static int relay_export_ool(struct relay_tx *tx, uint8_t *d) {
    uint32_t size = *(uint32_t *)(d + 12);
    uint64_t address;
    memcpy(&address, d, 8);
    __builtin_memset(d, 0, 9); /* never pass a sender VA or deallocate flag */
    if (!size) return MACH_MSG_SUCCESS;
    if (size > RELAY_MAX_OOL - tx->ool_bytes || tx->fds.count == RELAY_MAX_FDS) return MACH_SEND_NO_BUFFER;
    tx->ool_bytes += size;
    int fd = (int)sys2(SYS_memfd_create, "ioswine-mach-ool", 3);
    if (fd < 0) return MACH_SEND_NO_BUFFER;
    relay_add_fd(tx, fd, 1);
    if (sys2(SYS_ftruncate, fd, size)) return MACH_SEND_NO_BUFFER;
    long n;
    do { n = sys4(SYS_pwrite64, fd, address, size, 0); } while (n == -4);
    if (n != (long)size || sys3(SYS_fcntl, fd, 1033 /* F_ADD_SEALS */, 15)) return MACH_SEND_NO_BUFFER;
    return MACH_MSG_SUCCESS;
}
/* Commit only after the atomic sendmsg. A full socket or a bad later
 * descriptor leaves all names and OOL mappings in the sender's possession. */
static void relay_finish_tx(struct relay_tx *tx, int committed) {
    for (unsigned i = 0; i < tx->nmoves; ++i) {
        struct relay_move *m = &tx->moves[i];
        if (committed) {
            struct ipc_port *p = ipc_copyin_right(ipc_entry_lookup(m->name), m->disp, NULL);
            if (m->disp == MACH_MSG_TYPE_MOVE_RECEIVE) {
                p->kobject_kind = IPC_PORT_REMOTE;
                relay_release_proxy_locked(p);
            } else if (!m->lease) {
                if (ipc_delivered_type(m->disp) == MACH_MSG_TYPE_PORT_SEND_ONCE) {
                    --p->sorights;
                    if (p->kobject_kind == IPC_PORT_REMOTE) relay_release_proxy_locked(p);
                } else { ipc_release_send_locked(p); ipc_iokit_release_locked(p); }
            }
        } else if (m->lease) relay_remove_locked(m->lease);
    }
    if (committed) for (unsigned i = 0; i < tx->nunmap; ++i)
        mach_vm_deallocate(0x103, tx->unmap[i].address, tx->unmap[i].size);
    for (unsigned i = 0; i < tx->fds.count; ++i)
        if (tx->close_mask & (UINT64_C(1) << i)) sys1(SYS_close, tx->fds.fd[i]);
}
static int relay_send_locked(struct ipc_port *dest, mach_msg_header_t *user, uint32_t size) {
    if (size > RELAY_MAX_PACKET - sizeof(struct relay_header)) return MACH_SEND_NO_BUFFER;
    struct ipc_kmsg *k = kmsg_alloc(size);
    if (!k) return MACH_SEND_NO_BUFFER;
    memcpy(k->data, user, size);
    mach_msg_base_t *base = (void *)k->data;
    mach_msg_header_t *h = &base->header;
    h->msgh_size = size;
    unsigned remote = MACH_MSGH_BITS_REMOTE(h->msgh_bits), reply = MACH_MSGH_BITS_LOCAL(h->msgh_bits);
    int circular = 0;
    int rc = ipc_msg_desc_check(h, size, 1);
    if (!rc) rc = ipc_validate_transfer(h, dest, &circular);
    struct relay_tx *tx = &g_tx;
    tx->nmoves = tx->nunmap = tx->nsurfaces = tx->nmems = tx->ool_bytes = tx->fds.count = 0;
    tx->close_mask = 0;
    if (!rc) {
        tx->moves[tx->nmoves++] = (struct relay_move){h->msgh_remote_port, remote, NULL};
        if (h->msgh_local_port) rc = relay_export_right(tx, h->msgh_local_port, reply, &h->msgh_local_port, NULL);
    }
    h->msgh_remote_port = h->msgh_voucher_port = 0;
    h->msgh_bits = (h->msgh_bits & MACH_MSGH_BITS_COMPLEX) | MACH_MSGH_BITS(ipc_delivered_type(remote), ipc_delivered_type(reply));
    if (!rc && (h->msgh_bits & MACH_MSGH_BITS_COMPLEX)) {
        uint8_t *d = (void *)(base + 1);
        for (unsigned i = 0; !rc && i < base->body.msgh_descriptor_count; ++i) {
            if (d[11] == MACH_MSG_PORT_DESCRIPTOR) {
                *(uint32_t *)(d + 4) = 0;
                rc = relay_export_right(tx, *(mach_port_t *)d, d[10], (uint32_t *)d, (uint32_t *)(d + 4));
                d[10] = ipc_delivered_type(d[10]);
            } else if (d[11] == MACH_MSG_OOL_DESCRIPTOR || d[11] == MACH_MSG_OOL_VOLATILE_DESCRIPTOR) {
                uint64_t addr;
                memcpy(&addr, d, 8);
                int release = d[8];
                rc = relay_export_ool(tx, d);
                if (!rc && release && *(uint32_t *)(d + 12))
                    tx->unmap[tx->nunmap++] = (struct relay_unmap){addr, *(uint32_t *)(d + 12)};
            } else rc = MACH_SEND_INVALID_TYPE;
            d += ipc_descriptor_size(d[11]);
        }
    }
    if (!rc) {
        struct relay_header header = {RELAY_MAGIC, size, tx->nsurfaces, tx->nmems};
        size_t sbytes = tx->nsurfaces * sizeof(*tx->surfaces);
        size_t mbytes = tx->nmems * sizeof(*tx->mem_entries);
        size_t extra = sbytes + mbytes;
        const void *extra_ptr = NULL;
        if (sbytes && mbytes) {
            if (extra > sizeof(tx->extra_buf)) rc = MACH_SEND_NO_BUFFER;
            else {
                memcpy(tx->extra_buf, tx->surfaces, sbytes);
                memcpy(tx->extra_buf + sbytes, tx->mem_entries, mbytes);
                extra_ptr = tx->extra_buf;
            }
        } else if (sbytes) {
            extra_ptr = tx->surfaces;
        } else if (mbytes) {
            extra_ptr = tx->mem_entries;
        }
        if (!rc && sizeof(header) + size + extra > RELAY_MAX_PACKET) rc = MACH_SEND_NO_BUFFER;
        else if (!rc) {
            long n = relay_send(g_relay_slots[dest->relay_watch - 1].fd, &header, sizeof(header), h, size,
                                extra_ptr, extra, &tx->fds);
            if (n == -11) rc = MACH_SEND_TIMED_OUT;
            else if (n == -32 || n == -104) rc = MACH_SEND_INVALID_DEST;
            else if (n < 0) rc = MACH_SEND_NO_BUFFER;
        }
    }
    if (rc && RELAY_HAVE_SYMBOL(webkit_relay_tracing) && webkit_relay_tracing()) {
        struct ipc_line l = {0};
        ipc_line_str(&l, "[webkit] relay send failed kr="); ipc_line_hex(&l, (uint32_t)rc);
        ipc_line_str(&l, " msgid="); ipc_line_hex(&l, h->msgh_id);
        ipc_line_str(&l, " pid="); ipc_line_uint(&l, sys0(SYS_getpid));
        ipc_line_time(&l); ipc_line_flush(&l);
    }
    relay_finish_tx(tx, !rc);
    kmsg_release_storage(k);
    if (rc == MACH_SEND_INVALID_DEST) ipc_drop_receive_locked(dest);
    return rc;
}

struct relay_rx {
    struct relay_fds fds;
    unsigned next_fd, next_surface, next_mem, ool_bytes;
    const uint8_t *surfaces;
    unsigned nsurfaces;
    const uint8_t *mem_entries;
    unsigned nmems;
};
static int *relay_next_fd(struct relay_rx *rx) {
    return rx->next_fd < rx->fds.count ? &rx->fds.fd[rx->next_fd++] : NULL;
}
static int relay_import_right(struct relay_rx *rx, unsigned kind, unsigned type, struct ipc_port **result,
                              struct ipc_port *destination, unsigned limit, struct relay_slot **out_slot) {
    *result = NULL;
    if (out_slot) *out_slot = NULL;
    if (kind == R_NULL) return type == 0 || type == MACH_MSG_TYPE_PORT_SEND || type == MACH_MSG_TYPE_PORT_SEND_ONCE ||
                               (destination && type == MACH_MSG_TYPE_PORT_RECEIVE);
    int receive = kind == R_RECEIVE;
    if (receive && (!destination || limit > MACH_PORT_QLIMIT_LARGE)) return 0;
    int *identity = NULL;
    uint64_t cookie = 0;
    if (kind == R_SEND || receive) {
        identity = relay_next_fd(rx);
        if (!identity || !(cookie = relay_cookie(*identity))) return 0;
    }
    int *fd = relay_next_fd(rx);
    unsigned expected = receive ? MACH_MSG_TYPE_PORT_RECEIVE : kind == R_ONCE ? MACH_MSG_TYPE_PORT_SEND_ONCE : MACH_MSG_TYPE_PORT_SEND;
    if (!fd || type != expected) return 0;
    if (kind == R_SURFACE) {
        struct iosurface_relay meta;
        if (!RELAY_HAVE_SYMBOL(iosurface_relay_import_locked) || rx->next_surface == rx->nsurfaces) return 0;
        memcpy(&meta, rx->surfaces + rx->next_surface++ * sizeof(meta), sizeof(meta));
        *result = iosurface_relay_import_locked(&meta, *fd);
        if (!*result) return 0;
        *fd = -1;
        return 1;
    }
    if (kind == R_MEM_ENTRY) {
        struct relay_mem_entry meta;
        uint64_t extent = 0;
        if (rx->next_mem == rx->nmems) return 0;
        memcpy(&meta, rx->mem_entries + rx->next_mem++ * sizeof(meta), sizeof(meta));
        if (meta.reserved || !meta.size || (meta.offset & 4095u) || ((uint32_t)meta.prot & ~7u) ||
            meta.offset > (uint64_t)INT64_MAX || meta.size > (uint64_t)INT64_MAX - meta.offset ||
            !ipc_raw_mem_backing_size(*fd, &extent) || meta.offset + meta.size > extent) return 0;
        struct ipc_port *p = ipc_port_new(PORT_KOBJECT_MEM_ENTRY);
        if (!p) return 0;
        p->has_receive_right = 0;
        p->srights = 1;
        p->mem = (struct ipc_mem_entry){
            .fd = *fd,
            .prot = (int)meta.prot,
            .offset = meta.offset,
            .size = meta.size
        };
        *fd = -1;
        *result = p;
        return 1;
    }
    if (kind == R_SEMAPHORE) {
        if (!ipc_raw_is_eventfd(*fd)) return 0;
        struct ipc_port *p = ipc_port_new(PORT_KOBJECT_SEMAPHORE);
        if (!p) return 0;
        p->has_receive_right = 0;
        p->srights = 1;
        p->sem_fd = *fd;
        *fd = -1;
        *result = p;
        return 1;
    }
    if ((!receive && kind != R_SEND && kind != R_ONCE) || !relay_is_endpoint(*fd)) return 0;
    if (identity) {
        for (unsigned i = 4; i < MAX_PORTS; ++i) {
            struct ipc_port *p = &g_ports[i];
            if (p->in_use && p->relay_cookie == cookie) {
                if (receive) return 0;
                ipc_port_retain_send(p);
                *result = p;
                return 1; /* close redundant received fds after import */
            }
        }
    }
    struct ipc_port *p = ipc_port_new(receive ? PORT_KOBJECT_NONE : IPC_PORT_REMOTE);
    if (!p) return 0;
    struct relay_slot *slot = relay_add_locked(p, *fd, receive, kind == R_ONCE);
    if (!slot) { p->in_use = 0; return 0; }
    *fd = -1;
    p->has_receive_right = 0;
    if (receive) {
        p->receive_destination = destination;
        p->qlimit = limit;
        if (out_slot) *out_slot = slot;
    }
    if (identity) {
        p->relay_identity_fd = *identity;
        relay_fd_own(*identity, 1);
        *identity = -1;
        p->relay_cookie = cookie;
        p->srights = 1;
    } else p->sorights = 1;
    *result = p;
    return 1;
}

static int relay_import_ool(struct relay_rx *rx, uint8_t *d) {
    uint32_t size = *(uint32_t *)(d + 12);
    uint64_t address, dev, ino, extent;
    memcpy(&address, d, 8);
    if (address || d[8] || size > RELAY_MAX_OOL - rx->ool_bytes) return 0;
    if (!size) return 1;
    int *fd = relay_next_fd(rx);
    if (!fd || !relay_backing_info(*fd, &dev, &ino, &extent) || extent != size ||
        mach_vm_allocate(0x103, &address, size, 1 /* VM_FLAGS_ANYWHERE */)) return 0;
    long n;
    do { n = sys4(SYS_pread64, *fd, address, size, 0); } while (n == -4);
    if (n != (long)size) { mach_vm_deallocate(0x103, address, size); return 0; }
    rx->ool_bytes += size;
    memcpy(d, &address, 8);
    return 1;
}

static int relay_deliver(struct relay_slot *s, struct relay_rx *rx, const uint8_t *packet, size_t length, uint32_t pid) {
    struct relay_header prefix;
    if (!pid || length < sizeof(prefix)) return 0;
    memcpy(&prefix, packet, sizeof(prefix));
    if (prefix.magic != RELAY_MAGIC || prefix.size < sizeof(mach_msg_header_t) ||
        prefix.size > RELAY_MAX_PACKET || prefix.surfaces > RELAY_MAX_FDS ||
        prefix.mem_entries > RELAY_MAX_FDS ||
        prefix.surfaces + prefix.mem_entries > RELAY_MAX_FDS ||
        sizeof(prefix) + prefix.size + prefix.surfaces * sizeof(struct iosurface_relay) +
            prefix.mem_entries * sizeof(struct relay_mem_entry) != length) return 0;
    const mach_msg_header_t *wire = (const void *)(packet + sizeof(prefix));
    unsigned dest_type = s->once ? MACH_MSG_TYPE_PORT_SEND_ONCE : MACH_MSG_TYPE_PORT_SEND;
    if (wire->msgh_size != prefix.size || wire->msgh_remote_port || wire->msgh_voucher_port ||
        MACH_MSGH_BITS_REMOTE(wire->msgh_bits) != dest_type) return 0;
    /* Never range-probe a peer's purported OOL address or interpret its port
     * words as local names. Walk the bounded descriptor table as wire bytes. */
    struct ipc_kmsg *k = kmsg_alloc(prefix.size);
    if (!k) return 0;
    memcpy(k->data, wire, prefix.size);
    rx->surfaces = packet + sizeof(prefix) + prefix.size;
    rx->nsurfaces = prefix.surfaces;
    rx->mem_entries = rx->surfaces + prefix.surfaces * sizeof(struct iosurface_relay);
    rx->nmems = prefix.mem_entries;
    unsigned reply = MACH_MSGH_BITS_LOCAL(wire->msgh_bits);
    if (!relay_import_right(rx, wire->msgh_local_port, reply, &k->reply_port, NULL, 0, NULL)) goto reject;
    if (k->reply_port) { k->reply_gen = k->reply_port->gen; k->reply_type = reply; }
    struct relay_slot *imported_recv[RELAY_MAX_FDS];
    unsigned n_imported_recv = 0;
    k->is_complex = (wire->msgh_bits & MACH_MSGH_BITS_COMPLEX) != 0;
    if (k->is_complex) {
        mach_msg_base_t *base = (void *)k->data;
        if (k->size < sizeof(*base)) goto reject;
        uint8_t *d = (void *)(base + 1), *end = k->data + k->size;
        for (unsigned i = 0; i < base->body.msgh_descriptor_count; ++i) {
            if (!ipc_desc_fits(d, end, 12)) goto reject;
            unsigned step = ipc_descriptor_size(d[11]);
            if (!ipc_desc_fits(d, end, step)) goto reject;
            if (d[11] == MACH_MSG_PORT_DESCRIPTOR) {
                struct ipc_port *p;
                struct relay_slot *ns = NULL;
                if (!relay_import_right(rx, *(uint32_t *)d, d[10], &p, s->port, *(uint32_t *)(d + 4), &ns)) goto reject;
                if (ns && n_imported_recv < RELAY_MAX_FDS) imported_recv[n_imported_recv++] = ns;
                ipc_desc_store_port(d, p);
            } else if (d[11] == MACH_MSG_OOL_DESCRIPTOR || d[11] == MACH_MSG_OOL_VOLATILE_DESCRIPTOR) {
                if (!relay_import_ool(rx, d)) goto reject;
            } else goto reject;
            d += step;
            k->owned_desc_end = (uint32_t)(d - k->data);
        }
    }
    if (rx->next_fd != rx->fds.count || rx->next_surface != rx->nsurfaces || rx->next_mem != rx->nmems) goto reject;
    /* Bind kernel-verified SCM_CREDENTIALS peer PID to dedicated per-peer
     * ingress slots; a check-in with moved receive rights tags the new peer
     * slots rather than polluting a shared listener slot. */
    if (n_imported_recv) {
        for (unsigned i = 0; i < n_imported_recv; ++i) imported_recv[i]->peer_pid = pid;
    } else if (!s->once) {
        s->peer_pid = pid;
    }
    mach_port_t receive_name = ipc_port_get_name_for_recv(s->port);
    if (RELAY_HAVE_SYMBOL(webkit_relay_message_name)) {
        const char *name = webkit_relay_message_name(k->data, k->size, s->once ? receive_name : 0);
        if (name) {
            struct ipc_line l = {0};
            ipc_line_str(&l, "[webkit] relay rx "); ipc_line_str(&l, name);
            ipc_line_str(&l, " from pid="); ipc_line_uint(&l, pid);
            ipc_line_str(&l, " to pid="); ipc_line_uint(&l, sys0(SYS_getpid));
            /* CoreIPC inline/OOL; keep the bootstrap receipt format stable. */
            if (wire->msgh_id == 0x0dba0dba || wire->msgh_id == 0x0dba1dba) {
                ipc_line_str(&l, " surfaces="); ipc_line_uint(&l, rx->next_surface);
                ipc_line_str(&l, " memory_entries="); ipc_line_uint(&l, rx->next_mem);
                ipc_line_str(&l, " ool_bytes="); ipc_line_uint(&l, rx->ool_bytes);
                ipc_line_str(&l, " fds="); ipc_line_uint(&l, rx->next_fd);
                ipc_line_time(&l);
            }
            ipc_line_flush(&l);
        }
    }
    k->trust_uid = 501;
    k->trust_pid = pid; /* SCM_CREDENTIALS, not the bootstrap creator's SO_PEERCRED */
    if (!s->once) {
        ipc_port_retain_send(s->port);
        ipc_desc_store_port((void *)k->send_destination, s->port);
    }
    ipc_enqueue_locked(s->port, k, receive_name);
    return 1;
reject:
    kmsg_free(k);
    return 0;
}

void ipc_relay_ready(uint64_t tag) {
    /* Single epoll reader. Socket operations are nonblocking under ipc_lock;
     * normal queue insertion wakes both the futex and the kevent hook. */
    static _Alignas(8) uint8_t packet[RELAY_MAX_PACKET];
    unsigned index = (unsigned)tag;
    if (index >= MAX_PORTS) return;
    ipc_lock();
    struct relay_slot *s = &g_relay_slots[index];
    struct ipc_port *p = s->port;
    if (p && !s->paused && relay_tag(s) == tag) {
        if (!s->input) {
            if (RELAY_HAVE_SYMBOL(webkit_relay_tracing) && webkit_relay_tracing()) {
                struct ipc_line l = {0};
                ipc_line_str(&l, "[webkit] relay remote receiver gone slot="); ipc_line_uint(&l, index);
                ipc_line_str(&l, " pid="); ipc_line_uint(&l, sys0(SYS_getpid));
                ipc_line_time(&l); ipc_line_flush(&l);
            }
            ipc_drop_receive_locked(p); /* proxy HUP/ERR */
        }
        else if (p->msgcount >= p->qlimit && p->msgcount) {
            relay_unwatch(s->fd);
            s->paused = 1;
        } else {
            struct relay_rx rx = {0};
            uint32_t pid = 0;
            long n = relay_recv(s->fd, packet, sizeof(packet), &rx.fds, &pid);
            int ok = n > 0 && relay_deliver(s, &rx, packet, (size_t)n, pid);
            for (unsigned i = 0; i < rx.fds.count; ++i) if (rx.fds.fd[i] >= 0) sys1(SYS_close, rx.fds.fd[i]);
            if (n != -11 && !ok && !s->once && RELAY_HAVE_SYMBOL(webkit_relay_tracing) && webkit_relay_tracing()) {
                /* Last sender lost: the receiver sees NO_SENDERS (CoreIPC didClose). */
                const mach_msg_header_t *w = (const void *)(packet + sizeof(struct relay_header));
                struct ipc_line l = {0};
                ipc_line_str(&l, n == 0 ? "[webkit] relay sender closed" : n < 0 ? "[webkit] relay ingress error" :
                             "[webkit] relay rejected packet");
                if (n > (long)(sizeof(struct relay_header) + sizeof(*w))) {
                    ipc_line_str(&l, " msgid="); ipc_line_hex(&l, w->msgh_id);
                    ipc_line_str(&l, " bits="); ipc_line_hex(&l, w->msgh_bits);
                }
                ipc_line_str(&l, " n="); ipc_line_hex(&l, (uint64_t)n);
                ipc_line_str(&l, " from pid="); ipc_line_uint(&l, pid);
                ipc_line_str(&l, " slot="); ipc_line_uint(&l, index);
                ipc_line_str(&l, " to pid="); ipc_line_uint(&l, sys0(SYS_getpid));
                ipc_line_time(&l); ipc_line_flush(&l);
            }
            if (n != -11 && (!ok || s->once)) relay_end_ingress_locked(s, ok);
        }
    }
    ipc_unlock();
}
