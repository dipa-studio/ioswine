/* Private ipc.c include: a request is owned by the particular queued w00t
 * whose first descriptor holds this exact (slot, generation) receive right.
 * No cross-peer last-seen name, and no network work under ipc_lock. */
static void kmsg_free(struct ipc_kmsg *);
static void ipc_send_once_notify_port_locked(struct ipc_port *);
static int ipc_send_locked(mach_msg_header_t *, uint32_t, uint64_t);
static mach_port_name_t ipc_port_get_name_for_recv(struct ipc_port *);

/* A peer's receive right may be nameless but still live while queued. Only
 * collect an endpoint recorded in an actual DNS handshake AFTER destruction
 * has advanced its generation and the last namespace/queue reference is gone. */
static void dns_reap_port(struct ipc_port *p) {
    if (p && p->dns_peer_gen && p->gen != p->dns_peer_gen && p->in_use && !p->has_receive_right &&
        p->kobject_kind == PORT_KOBJECT_NONE && !p->queue_head && !p->sorights &&
        !ipc_port_get_name_for_recv(p)) {
        p->gen++; /* invalidate any outstanding descriptor token before slot reuse */
        p->in_use = 0;
        p->dns_peer_gen = 0;
    }
}

static void dns_note_rights(struct ipc_kmsg *m, const mach_msg_base_t *received) {
    if (!m->is_complex || m->size != sizeof(*received) + 2 * sizeof(mach_msg_port_descriptor_t) ||
        received->header.msgh_id != 0x77303074 || received->body.msgh_descriptor_count != 2)
        return;
    const mach_msg_port_descriptor_t *rights = (const void *)(received + 1);
    if (!rights[0].name || !rights[1].name || rights[0].type || rights[1].type ||
        rights[0].disposition != MACH_MSG_TYPE_PORT_RECEIVE ||
        rights[1].disposition != MACH_MSG_TYPE_PORT_SEND)
        return;
    struct ipc_port *listener = ipc_launchd_listener_lookup_locked();
    const uint8_t *desc = m->data + sizeof(*received);
    struct ipc_port *a = ipc_desc_load_port(desc), *b = ipc_desc_load_port(desc + sizeof(*rights));
    if (listener && a && b && b != listener && a != b && b->kobject_kind == PORT_KOBJECT_NONE &&
        ipc_desc_load_port((uint8_t *)a->listener_token) == listener &&
        ipc_port_get_name_for_recv(listener) == received->header.msgh_local_port) {
        a->dns_peer_gen = a->gen;
        b->dns_peer_gen = b->gen;
    }
}

/* A raw DNS pump thread is not an Apple pthread. Use the normal send queue
 * and knote wakeups without running ipc_msg's caller-side UI startup hooks. */
int dnssd_live_send(mach_msg_header_t *h, uint32_t len) {
    ipc_lock();
    int r = ipc_send_locked(h, len, MACH_SEND_MSG | MACH_SEND_TIMEOUT);
    ipc_unlock();
    return r;
}
static struct pending_dns {
    struct ipc_kmsg *handshake, *first, *last;
    unsigned count;
} dns_pending[16];

static struct pending_dns *dns_find_handoff(struct ipc_port *dest, const mach_msg_header_t *h,
                                            uint32_t size) {
    if (h->msgh_bits & MACH_MSGH_BITS_COMPLEX || size > 4096 ||
        (h->msgh_id != XW_MSGH_ID_XPC && h->msgh_id != 0x40000000) || !h->msgh_local_port ||
        MACH_MSGH_BITS_REMOTE(h->msgh_bits) != MACH_MSG_TYPE_COPY_SEND ||
        MACH_MSGH_BITS_LOCAL(h->msgh_bits) != MACH_MSG_TYPE_MAKE_SEND_ONCE)
        return NULL;
    struct ipc_port *listener = ipc_launchd_listener_lookup_locked();
    if (!listener || ipc_desc_load_port((uint8_t *)dest->listener_token) != listener)
        return NULL;
    for (struct ipc_kmsg *m = listener->queue_head; m; m = m->next) {
        const mach_msg_base_t *b = (const void *)m->data;
        const mach_msg_port_descriptor_t *p = (const void *)(b + 1);
        if (m->size != sizeof(*b) + 2 * sizeof(*p) || !m->is_complex || b->header.msgh_id != 0x77303074 ||
            b->body.msgh_descriptor_count != 2 || p[0].type ||
            p[0].disposition != MACH_MSG_TYPE_MOVE_RECEIVE || p[1].type ||
            ipc_desc_load_port((const uint8_t *)p) != dest)
            continue;
        struct pending_dns *empty = NULL;
        for (unsigned i = 0; i < 16; i++) {
            struct pending_dns *s = dns_pending + i;
            if (s->handshake == m)
                return s->count < 32 ? s : NULL;
            if (!s->handshake)
                empty = s;
        }
        if (empty)
            empty->handshake = m;
        return empty;
    }
    return NULL;
}
static void dns_finish_handoff(struct ipc_kmsg *m, const mach_msg_base_t *received) {
    for (unsigned i = 0; i < 16; i++) {
        struct pending_dns *s = dns_pending + i;
        if (s->handshake != m)
            continue;
        struct ipc_kmsg *request = s->first;
        *s = (struct pending_dns){0};
        const mach_msg_port_descriptor_t *rights = received ? (const void *)(received + 1) : NULL;
        struct ipc_port *p = rights && rights[0].name && rights[1].name
                                 ? ipc_desc_load_port(m->data + sizeof(*received))
                                 : NULL;
        while (request) {
            struct ipc_kmsg *next = request->next;
            if (p) {
                request->next = NULL;
                if (p->queue_tail)
                    p->queue_tail->next = request;
                else
                    p->queue_head = request;
                p->queue_tail = request;
                request->seqno = ++p->seqno;
                p->msgcount++;
            } else {
                if (request->reply_port && request->reply_port->gen == request->reply_gen)
                    ipc_send_once_notify_port_locked(request->reply_port);
                kmsg_free(request);
            }
            request = next;
        }
        if (p && p->queue_head)
            ipc_enqueue_hook_deferred(rights[0].name, p->queue_head->size);
        ipc_notify_all();
        return;
    }
}
