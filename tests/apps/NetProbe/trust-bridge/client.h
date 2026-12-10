/* Included after mach.h in the client IPC translation unit. */
static mach_port_t tb_inbox, tb_service;
static unsigned tb_pending;
static const char *tb_path;
#ifndef TB_EXCHANGE_MS
#define TB_EXCHANGE_MS 20000
#endif

static int tb_intercept_locked(mach_msg_header_t *h,uint32_t n,struct ipc_port *dest,int *kr) {
    if (!tb_service || dest->kobject_kind!=PORT_KOBJECT_SVCHOST || h->msgh_id==0x77303074 ||
        (dest->svc_alias!=tb_service && dest!=ipc_port_from_name(tb_service))) return 0;
    if (!h->msgh_local_port) { *kr=0; return 1; } /* no one-way analytics in this bridge */
    *kr=MACH_SEND_INVALID_REPLY;
    unsigned local=MACH_MSGH_BITS_LOCAL(h->msgh_bits);
    struct ipc_entry *reply=ipc_entry_lookup(h->msgh_local_port);
    if (!reply || !reply->port || reply->port->kobject_kind || !reply->port->has_receive_right ||
        (local!=MACH_MSG_TYPE_MAKE_SEND_ONCE && local!=MACH_MSG_TYPE_MOVE_SEND_ONCE) ||
        MACH_MSGH_BITS_REMOTE(h->msgh_bits)!=MACH_MSG_TYPE_COPY_SEND) return 1;
    *kr=MACH_SEND_NO_BUFFER;
    if (tb_pending>=TB_JOBS) return 1;
    /* ipc_msg2 already populated the header. Snapshot the descriptor table
     * before its bounds check and normal IPC copyin. The permanent inbox
     * keeps its receive right even across an unlocked OOL copy. */
    struct ipc_kmsg *copy=kmsg_alloc(n<=TB_MAX+256 ? n : sizeof(*h));
    if (!copy) return 1;
    memcpy(copy->data,h,copy->size);
    mach_msg_header_t *m=(void *)copy->data;
    if (copy->size!=n || !tb_check_send_locked(m,n)) {
        n=sizeof(*m); /* worker returns the structured service error */
        m->msgh_bits=MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND,local);
    }
    m->msgh_size=n; m->msgh_remote_port=tb_inbox;
    ++tb_pending;
    *kr=tb_send_locked(m,n,MACH_SEND_MSG,0);
    if (*kr) --tb_pending;
    kmsg_free(copy);
    return 1;
}

static int tb_exchange(struct tb_frame *f,uint32_t *daemon_pid,int64_t end) {
    uint64_t id=f->id;
    int fd=tb_socket(tb_path,0);
    if (fd<0) return 0;
    int ok=tb_write_frame(fd,f,end) && tb_credential(fd,daemon_pid,end) &&
           tb_read_frame(fd,f,0,end) && f->id==id;
    tb_close(fd);
    return ok;
}

/* Only copy out the held send-once right for the duration of the final
 * locked send. Never save a namespace name across socket I/O. */
static int tb_finish_locked(struct ipc_port *p,uint32_t gen,struct tb_frame *f,uint32_t daemon_pid) {
    if (!p || !p->in_use || p->gen!=gen || !p->has_receive_right || p->kobject_kind) return 0;
    mach_port_t once=ipc_right_copyout(p,MACH_MSG_TYPE_PORT_SEND_ONCE);
    if (!once) return 0;
    mach_msg_header_t h={.msgh_bits=MACH_MSG_TYPE_MOVE_SEND_ONCE,.msgh_remote_port=once};
    if (!tb_publish_locked(f,h,282,daemon_pid)) return 1;
    ipc_entry_free(ipc_entry_lookup(once)); /* still an in-flight right */
    return 0;
}

void tb_worker(void) {
    static uint8_t recv[TB_MAX+512] __attribute__((aligned(16)));
    uint64_t id=0;
    for (;;) {
        ipc_lock();
        struct ipc_kmsg *k;
        while (!(k=ipc_port_from_name(tb_inbox)->queue_head)) {
            uint32_t g=__atomic_load_n(&g_ipc_generation,__ATOMIC_ACQUIRE);
            ipc_unlock(); sys4(SYS_futex,&g_ipc_generation,FUTEX_WAIT_PRIVATE,g,0); ipc_lock();
        }
        struct ipc_port *p=k->reply_port;
        uint32_t gen=k->reply_gen;
        k->reply_port=NULL; k->reply_type=0; /* transfer exactly one in-flight right */
        int kr=ipc_rcv_locked(recv,MACH_RCV_MSG|MACH_RCV_TIMEOUT,sizeof(recv),tb_inbox,0);
        ipc_unlock();
        struct tb_frame *f=tb_alloc();
        if (!f) sys_exit_group(71); /* no storage even for a service-error envelope */
        uint32_t pid=0;
        int ok= !kr && tb_flatten((void *)recv,f,1);
        int unsupported=0;
        if (ok && ++id) {
            f->id=id;
            ok=tb_exchange(f,&pid,tb_now()+TB_EXCHANGE_MS);
        } else {
            unsupported= !kr && tb_unsupported_op(f);
            ok=0;
        }
        if (!ok) { pid=0; tb_error(f); }
        ipc_lock();
        int delivered=tb_finish_locked(p,gen,f,pid);
        if (!delivered) {
            tb_free(f);
            if (p && p->in_use && p->gen==gen && p->has_receive_right && !p->kobject_kind) {
                ipc_send_once_notify_port_locked(p); ipc_notify_all();
            } else if (p && p->in_use && p->sorights &&
                       (p->gen==gen || (p->gen==gen+1 && !p->has_receive_right))) --p->sorights;
        }
        --tb_pending;
        ipc_unlock();
        ipc_print_str(delivered && ok ? "[trust-bridge] daemon reply delivered\n" :
                      delivered && unsupported ? "[trust-bridge] unsupported operation rejected locally\n" :
                      delivered ? "[trust-bridge] local service error\n" : "[trust-bridge] reply right lost\n");
    }
}

int tb_runtime_init(void) {
    int rc=svchost_init();
    tb_path=lsk_getenv("IOSWINE_TRUST_BRIDGE_SOCK");
    if (rc || !tb_path || *tb_path!='/' || tb_service) return rc;
    if (g_ipc_trace || svchost_lookup_port("com.apple.trustd") ||
        ipc_port_allocate(0,MACH_PORT_RIGHT_RECEIVE,&tb_inbox) ||
        ipc_port_insert_right(0,tb_inbox,tb_inbox,MACH_MSG_TYPE_MAKE_SEND) || !tb_start_worker()) return KERN_FAILURE;
    /* Publish the usual lookup/w00t alias. No synchronous evaluator runs. */
    extern int tb_unsupported(xw_reader *,xw_builder *,void *);
    rc=service_register("com.apple.trustd",tb_unsupported);
    ipc_lock();
    if (!rc) tb_service=svchost_lookup_port("com.apple.trustd");
    ipc_unlock();
    return rc;
}
int tb_unsupported(xw_reader *r,xw_builder *b,void *ctx) {
    (void)r; (void)ctx;
    return xw_dict_begin(b) || xw_dict_add_dict_begin(b,"error") ||
           xw_dict_add_string(b,"domain","NSOSStatusErrorDomain") || xw_dict_add_int64(b,"code",-4) ||
           xw_dict_end(b) || xw_dict_end(b);
}
