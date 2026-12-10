/* Included in the private ipc.c: the caller owns ipc_lock at every *_locked
 * boundary. Mach names never appear in an AF_UNIX frame. */
#include "bridge.h"
void *memset(void *, int, size_t);

static struct tb_frame *tb_alloc(void) {
    void *p = sys_mmap(0,sizeof(struct tb_frame),PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    return (uintptr_t)p >= (uintptr_t)-4095 ? NULL : p;
}
static void tb_free(struct tb_frame *f) { if (f) sys_munmap(f,sizeof(*f)); }
static uint32_t tb_round(uint32_t n) { return (n + TB_PAGE - 1) & ~(TB_PAGE-1); }
static int tb_shape(const mach_msg_header_t *h, uint32_t size, xw_envelope *e) {
    if (size > TB_MAX + 256 || xw_envelope_parse(h,size,e) || e->size != size ||
        e->payload_len < 20 || e->payload_len > TB_MAX || !e->payload) return 0;
    if (e->body_is_ool && size != 44 + 12 * e->ndescs) return 0;
    for (unsigned i = 0; i < e->ndescs; ++i) {
        const xw_desc *d = &e->descs[i];
        if (!d->obj || d->obj > UINT32_MAX || (d->disposition != MACH_MSG_TYPE_MOVE_SEND &&
            d->disposition != MACH_MSG_TYPE_COPY_SEND)) return 0;
    }
    return 1;
}

/* Called only after a real Mach receive. The kernel has copied the OOL
 * mapping into this namespace. Always dispose of receiver resources, even
 * after a length/identity failure. ipc.c's copyout allocates receiver VM
 * independently of the sender-side deallocate bit. */
static int tb_flatten(mach_msg_header_t *h, struct tb_frame *f, int request) {
    xw_envelope e;
    int ok = tb_shape(h,h->msgh_size,&e);
    if (ok) {
        uint32_t root_size;
        memcpy(&root_size,e.payload+12,4);
        ok = root_size <= e.payload_len-16;
        f->cpx = ok ? 16+root_size : 0;
        ok = ok && (f->cpx == e.payload_len || (e.body_is_ool && tb_round(f->cpx) == e.payload_len));
        f->msgid=h->msgh_id; f->ool=e.body_is_ool; f->count=e.ndescs;
        if (ok) {
            memcpy(f->bytes,e.payload,f->cpx);
            ok = tb_inspect(f,request);
        }
        uint32_t pos = f->cpx;
        for (unsigned i=0; ok && i<e.ndescs; ++i) {
            struct ipc_mem_entry m;
            if (ipc_mem_entry_lookup((mach_port_t)e.descs[i].obj,&m)) { ok=0; break; }
            uint32_t n = f->lengths[i];
            ok = (m.prot & PROT_READ) && n <= m.size && m.offset <= INT64_MAX-n &&
                 sys4(SYS_pread64,m.fd,f->bytes+pos,n,m.offset) == n;
            tb_close(m.fd);
            pos += n;
        }
    }
    /* Incoming envelopes were bounded at send time. Mark the owned leading
     * VM copy for destroy, including when CPX validation failed. */
    if ((h->msgh_bits & MACH_MSGH_BITS_COMPLEX) && h->msgh_size >= 44) {
        uint8_t *d=(uint8_t *)h+28;
        if (d[11] == MACH_MSG_OOL_DESCRIPTOR || d[11] == MACH_MSG_OOL_VOLATILE_DESCRIPTOR) d[8]=1;
    }
    ipc_msg_destroy(h);
    return ok;
}

/* A published kmsg owns only flat bytes. No receiver memory-entry name or
 * VM extent exists while it can still be dropped or fail MACH_RCV_LARGE. */
static int tb_materialize(struct tb_frame *f, mach_msg_header_t *h) {
    uint8_t *out=(uint8_t *)(h+1);
    uint32_t ndesc=f->count+f->ool;
    if (ndesc) {
        memcpy(out,&ndesc,4); out+=4;
    }
    uint64_t addr=0;
    if (f->ool) {
        mach_msg_ool_descriptor_t d={.deallocate=1,.copy=1,.type=MACH_MSG_OOL_DESCRIPTOR,.size=tb_round(f->cpx)};
        if (mach_vm_allocate(ipc_task_self(),&addr,d.size,1) || !addr) return 0;
        memcpy((void *)(uintptr_t)addr,f->bytes,f->cpx);
        d.address=addr;
        memcpy(out,&d,sizeof(d)); out+=sizeof(d);
    }
    mach_port_t names[XW_MAX_DESCS]={0};
    uint32_t pos=f->cpx;
    for (unsigned i=0;i<f->count;++i) {
        uint32_t n=f->lengths[i];
        struct ipc_mem_entry m={.fd=(int)sys2(SYS_memfd_create,"trust-data",1),.size=tb_round(n),.prot=PROT_READ};
        if (m.fd >= 0 && !sys2(SYS_ftruncate,m.fd,m.size) &&
            sys4(SYS_pwrite64,m.fd,f->bytes+pos,n,0)==n) names[i]=ipc_mem_entry_create(&m);
        if (!names[i]) {
            tb_close(m.fd);
            while (i) ipc_port_deallocate(0,names[--i]);
            if (addr) mach_vm_deallocate(0,addr,tb_round(f->cpx));
            return 0;
        }
        mach_msg_port_descriptor_t d={.name=names[i],.disposition=MACH_MSG_TYPE_PORT_SEND};
        memcpy(out,&d,sizeof(d)); out+=sizeof(d); pos+=n;
    }
    if (!f->ool) memcpy(out,f->bytes,f->cpx);
    return 1;
}

/* Internal sends still use normal Mach validation, copyin and enqueue. The
 * last parameter suppresses the bridge hook for this call only, even when
 * IPC drops its lock for an OOL copy. */
static int tb_send_locked(mach_msg_header_t *,uint32_t,uint64_t,int intercept);
static int tb_publish_locked(struct tb_frame *f, mach_msg_header_t h, uint32_t uid, uint32_t pid) {
    uint32_t size=sizeof(h)+(f->count||f->ool ? 4 : 0)+12*f->count+(f->ool ? 16 : f->cpx);
    struct ipc_port *dest=ipc_port_from_name(h.msgh_remote_port);
    int is_send_once = MACH_MSGH_BITS_REMOTE(h.msgh_bits) == MACH_MSG_TYPE_MOVE_SEND_ONCE;
    if (!dest || dest->kobject_kind || !dest->has_receive_right || (!is_send_once && dest->msgcount >= dest->qlimit))
        return MACH_SEND_NO_BUFFER;
    struct ipc_kmsg *scratch=kmsg_alloc(size);
    if (!scratch) return MACH_SEND_NO_BUFFER;
    memset(scratch->data,0,size);
    h.msgh_size=size; h.msgh_id=f->msgid;
    memcpy(scratch->data,&h,sizeof(h));
    int kr=tb_send_locked((void *)scratch->data,size,MACH_SEND_MSG,0);
    kmsg_free(scratch);
    if (!kr) {
        dest->queue_tail->tb_frame=f;
        dest->queue_tail->tb_uid=uid;
        dest->queue_tail->tb_pid=pid;
    }
    return kr;
}

static void tb_trailer(uint8_t *p,uint32_t size,const struct ipc_kmsg *k) {
    if (!k->tb_pid) return;
    uint32_t *w=(void *)p;
    if (size>=20) w[3]=w[4]=k->tb_uid;
    if (size>=52) {
        w[5]=w[6]=w[7]=w[8]=w[9]=k->tb_uid;
        w[10]=k->tb_pid;
        w[11]=0; w[12]=1; /* fresh guest process, first exec */
    }
}

/* Stable copy of the complete Mach descriptor table; no wire-controlled
 * memory entry can refer to any object other than readable local data. */
static int tb_check_send_locked(mach_msg_header_t *h, uint32_t size) {
    xw_envelope e;
    if (!tb_shape(h,size,&e)) return 0;
    if (e.body_is_ool && !ipc_range_mapped((uintptr_t)e.payload,e.payload_len)) return 0;
    for (unsigned i=0;i<e.ndescs;i++) {
        struct ipc_entry *entry=ipc_entry_lookup((mach_port_t)e.descs[i].obj);
        if (!entry || !(entry->type & MACH_PORT_TYPE_SEND) || !entry->port ||
            entry->port->kobject_kind!=PORT_KOBJECT_MEM_ENTRY || !(entry->port->mem.prot & PROT_READ)) return 0;
    }
    return 1;
}
