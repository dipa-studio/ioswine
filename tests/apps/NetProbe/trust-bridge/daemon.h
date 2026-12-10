static struct ipc_port *tb_waiting;
static uint32_t tb_waiting_gen;
static const char *tb_path;
static mach_port_t tb_connection,tb_endpoint,tb_listener;
static uint32_t tb_client_pid;

/* Bound Apple's genuine asynchronous send before generic IPC allocates OOL
 * VM. Preserve the normal MOVE_SEND_ONCE -> queue -> receive path. */
static int tb_intercept_locked(mach_msg_header_t *h,uint32_t n,struct ipc_port *p,int *kr) {
    if (p!=tb_waiting || p->gen!=tb_waiting_gen) return 0;
    *kr=MACH_SEND_INVALID_HEADER;
    if (h->msgh_bits!=(MACH_MSG_TYPE_MOVE_SEND_ONCE|(h->msgh_bits&MACH_MSGH_BITS_COMPLEX)) ||
        h->msgh_local_port || h->msgh_voucher_port || h->msgh_id!=XW_MSGH_ID_XPC_REPLY ||
        n>TB_MAX+256) return 1;
    struct ipc_kmsg *copy=kmsg_alloc(n);
    if (!copy) { *kr=MACH_SEND_NO_BUFFER; return 1; }
    memcpy(copy->data,h,n);
    if (tb_check_send_locked((void *)copy->data,n))
        *kr=tb_send_locked((void *)copy->data,n,MACH_SEND_MSG,0);
    kmsg_free(copy);
    return 1;
}

static int tb_connection_live_locked(void) {
    struct ipc_port *listener=ipc_launchd_listener_lookup_locked();
    struct ipc_port *peer=ipc_port_from_name(tb_connection);
    if (!listener || listener!=ipc_port_from_name(tb_listener) || !peer || !peer->has_receive_right ||
        ipc_desc_load_port((const uint8_t *)peer->listener_token)!=listener) return 0;
    struct ipc_entry *recv=ipc_entry_lookup(ipc_port_get_name_for_recv(peer));
    return recv && (recv->type & MACH_PORT_TYPE_RECEIVE);
}

static int tb_connect_mach(uint32_t pid) {
    if (tb_client_pid) return pid==tb_client_pid && tb_connection;
    tb_client_pid=pid;
    mach_port_options_t opts={.flags=0x283f,.mpl={6},.service_port_name=tb_listener};
    if (ipc_port_construct(0,&opts,0,&tb_connection)) return 0;
    opts.flags=0x28ab;
    if (ipc_port_construct(0,&opts,0,&tb_endpoint)) return 0;
    struct { mach_msg_base_t base; mach_msg_port_descriptor_t conn,endpoint; } woot={
        .base={{.msgh_bits=MACH_MSGH_BITS_COMPLEX|MACH_MSG_TYPE_COPY_SEND,.msgh_size=sizeof(woot),
                .msgh_remote_port=tb_listener,.msgh_id=0x77303074},{2}},
        .conn={.name=tb_connection,.disposition=MACH_MSG_TYPE_MOVE_RECEIVE},
        .endpoint={.name=tb_endpoint,.disposition=MACH_MSG_TYPE_MAKE_SEND}};
    ipc_lock();
    struct ipc_port *listener=ipc_launchd_listener_lookup_locked();
    int ok=listener && listener==ipc_port_from_name(tb_listener) && !ipc_send_locked(&woot.base.header,sizeof(woot),MACH_SEND_MSG);
    if (ok) {
        listener->queue_tail->tb_pid=pid;
        listener->queue_tail->tb_uid=501;
    }
    ipc_unlock();
    if (!ok) return 0;
    /* Moving a receive right clears has_receive_right until libxpc dequeues
     * w00t. Its send name alone is not evidence of descriptor copyout. */
    int64_t end=tb_now()+5000;
    while (tb_now()<end) {
        ipc_lock();
        ok=tb_connection_live_locked();
        ipc_unlock();
        if (ok) return 1;
        struct { long sec,nsec; } delay={0,1000000}; sys2(SYS_nanosleep,&delay,0);
    }
    return 0;
}

static int tb_rpc(struct tb_frame **owned,uint32_t pid) {
    static uint8_t recv[TB_MAX+512] __attribute__((aligned(16)));
    struct tb_frame *request=*owned;
    uint64_t id=request->id;
    mach_port_t answer;
    if (!tb_connect_mach(pid) || ipc_port_allocate(0,MACH_PORT_RIGHT_RECEIVE,&answer)) return 0;
    mach_msg_header_t h={.msgh_remote_port=tb_connection,.msgh_local_port=answer,
        .msgh_bits=MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND,MACH_MSG_TYPE_MAKE_SEND_ONCE)};
    ipc_lock();
    tb_waiting=ipc_port_from_name(answer); tb_waiting_gen=tb_waiting->gen;
    int kr=tb_connection_live_locked() ? tb_publish_locked(request,h,501,pid) : MACH_SEND_INVALID_DEST;
    if (!kr) *owned=NULL; /* now belongs to the request kmsg */
    ipc_unlock();
    if (kr) return 0;
    ipc_lock();
    uint32_t opts=MACH_RCV_MSG|MACH_RCV_LARGE|MACH_RCV_TIMEOUT|(3u<<24);
    kr=ipc_rcv_locked(recv,opts,4096,answer,15000);
    mach_msg_header_t *reply=(void *)recv;
    if (kr==MACH_RCV_TOO_LARGE && reply->msgh_size<=sizeof(recv))
        kr=ipc_rcv_locked(recv,opts,sizeof(recv),answer,0);
    tb_waiting=NULL;
    ipc_unlock();
    /* A timeout terminates this single-client daemon below. Never recycle a
     * receiver while an Apple sender may be copying an OOL reply to it. */
    if (kr) return 0;
    ipc_port_destroy(0,answer);
    *owned=tb_alloc();
    if (!*owned || !tb_flatten(reply,*owned,0)) return 0;
    (*owned)->id=id;
    ipc_print_str((*owned)->ool ? "[trust-bridge] Apple reply: whole OOL\n" : "[trust-bridge] Apple reply: inline body\n");
    if ((*owned)->count) ipc_print_str("[trust-bridge] Apple reply: data memory entries\n");
    return 1;
}

void tb_worker(void) {
    for (;;) {
        ipc_lock();
        struct ipc_port *p=ipc_launchd_listener_lookup_locked();
        if (p) {
            tb_listener=ipc_right_copyout(p,MACH_MSG_TYPE_PORT_SEND);
            if (tb_listener && ipc_entry_lookup(tb_listener)->urefs==1) { ++p->mscount; ++p->srights; }
        }
        ipc_unlock();
        if (tb_listener) break;
        struct { long sec,nsec; } ts={0,10000000}; sys2(SYS_nanosleep,&ts,0);
    }
    int server=tb_socket(tb_path,1);
    if (server<0) { ipc_print_str("[trust-bridge] bind failed\n"); return; }
    ipc_print_str("[trust-bridge] listener right live; socket ready\n");
    struct trust_replay_window replay={0};
    for (;;) {
        int fd=tb_accept(server);
        if (fd<0) { if (fd==-4) continue; return; }
        struct tb_frame *f=tb_alloc();
        uint32_t pid;
        int64_t end=tb_now()+20000;
        int ok=f && tb_credential(fd,&pid,end) && tb_read_frame(fd,f,1,end) &&
               (!tb_client_pid || pid==tb_client_pid) && trust_accept_id(&replay,f->id);
        if (ok) {
            if (!tb_rpc(&f,pid)) {
                ipc_print_str("[trust-bridge] Mach exchange failed\n");
                tb_close(fd); sys_exit_group(72);
            }
            tb_write_frame(fd,f,end);
        }
        tb_close(fd); tb_free(f);
    }
}
int tb_runtime_init(void) {
    int rc=svchost_init();
    tb_path=lsk_getenv("IOSWINE_TRUST_BRIDGE_SOCK");
    if (rc || !tb_path || !tb_equal(lsk_getenv("IOSWINE_TRUST_LAUNCH"),"declare")) return rc;
    return !g_ipc_trace && tb_start_worker() ? 0 : KERN_FAILURE;
}
