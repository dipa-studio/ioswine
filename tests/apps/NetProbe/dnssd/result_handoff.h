/* Included inside the private ipc.c only. ipc_lock protects this one-shot
 * handoff. While w00t owns the receive right, hold one inline request for
 * that exact peer. Publish it on copyout, or dispose of it with the handshake. */
extern int netprobe_result_active;
static void kmsg_free(struct ipc_kmsg *);
static void ipc_send_once_notify_port_locked(struct ipc_port *);

static struct ipc_kmsg *result_woot, *result_request;

static struct ipc_kmsg *result_pending_woot(struct ipc_port *peer, const mach_msg_header_t *h,
                                            uint32_t size) {
    if (!netprobe_result_active || result_woot) return NULL;
    struct ipc_port *listener = ipc_launchd_listener_lookup_locked();
    if (!listener || ipc_desc_load_port((const uint8_t *)peer->listener_token) != listener) return NULL;
    for (struct ipc_kmsg *k = listener->queue_head; k; k = k->next) {
        const mach_msg_base_t *base = (const void *)k->data;
        const mach_msg_port_descriptor_t *ports = (const void *)(k->data + sizeof(*base));
        if (!k->is_complex || k->size != sizeof(*base) + 2 * sizeof(*ports) ||
            base->header.msgh_id != 0x77303074 || base->body.msgh_descriptor_count != 2 ||
            ports[0].type != MACH_MSG_PORT_DESCRIPTOR || ports[0].disposition != MACH_MSG_TYPE_MOVE_RECEIVE ||
            ports[1].type != MACH_MSG_PORT_DESCRIPTOR || ipc_desc_load_port((const uint8_t *)ports) != peer) continue;

        ipc_print_str("[dnssd-result] send during w00t: msg_id=0x"); ipc_print_hex(h->msgh_id);
        ipc_print_str(" bits=0x"); ipc_print_hex(h->msgh_bits); ipc_print_str("\n");
        if ((h->msgh_id != XW_MSGH_ID_XPC && h->msgh_id != 0x40000000) || !h->msgh_local_port ||
            MACH_MSGH_BITS_REMOTE(h->msgh_bits) != MACH_MSG_TYPE_COPY_SEND ||
            MACH_MSGH_BITS_LOCAL(h->msgh_bits) != MACH_MSG_TYPE_MAKE_SEND_ONCE) return NULL;
        /* Do not stage a transfer of descriptors or OOL storage. */
        if ((h->msgh_bits & MACH_MSGH_BITS_COMPLEX) &&
            (size < sizeof(*base) || ((const mach_msg_base_t *)h)->body.msgh_descriptor_count)) return NULL;
        return k;
    }
    return NULL;
}

static void result_drop_request(void) {
    struct ipc_kmsg *request = result_request;
    result_request = result_woot = NULL;
    struct ipc_port *reply = request->reply_port;
    if (reply && reply->in_use && reply->gen == request->reply_gen) {
        ipc_send_once_notify_port_locked(reply);
        ipc_notify_all();
    }
    kmsg_free(request);
}

static void result_deliver_request(const mach_msg_base_t *received) {
    const mach_msg_port_descriptor_t *ports = (const void *)(received + 1);
    struct ipc_port *peer = ipc_desc_load_port(result_woot->data + sizeof(*received));
    if (!peer || !ports[0].name || !ports[1].name) return; /* kmsg_free cancels it */
    struct ipc_kmsg *request = result_request;
    result_request = result_woot = NULL;
    if (peer->queue_tail) peer->queue_tail->next = request;
    else peer->queue_head = request;
    peer->queue_tail = request;
    request->seqno = ++peer->seqno;
    peer->msgcount++;
    ipc_enqueue_hook_deferred(ports[0].name, peer->queue_head->size);
    ipc_notify_all();
}
