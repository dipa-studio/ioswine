/* Native stand-ins for the two Apple executables only. The private IPC,
 * launchd observer, service registration, relay, and socket bytes are real. */
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "ipc.c"
#include "daemons.h"
#include "dnssd.h"

#define UNUSED(fn) int fn(const mach_msg_header_t *h,uint32_t n,uint8_t *b,uint32_t c,uint32_t *l) \
    { (void)h;(void)n;(void)b;(void)c;(void)l;abort(); }
UNUSED(bks_display_process_msg) UNUSED(iokit_process_msg) UNUSED(hidsys_process_msg) UNUSED(notifyd_process_msg)
int hidsys_is_enabled(void) { return 0; }
void fakeboard_note_w00t(uint32_t s,uint32_t e) { (void)s;(void)e; }
int fakeboard_next_callout(uint8_t *b,uint32_t c,uint32_t *l,uint32_t *i) { (void)b;(void)c;(void)l;(void)i;return 0; }
void snapshot_init(void) {} void carender_init(void) {}
int cfprefsd_init(void) { return KERN_SUCCESS; }
int notifyd_init(void) { return KERN_SUCCESS; }
int mg_init(void) { return KERN_SUCCESS; }
int secitem_init(void) { return KERN_SUCCESS; }
int containermanager_init(void) { return KERN_SUCCESS; }
int audiosession_init(void) { return KERN_SUCCESS; }
int lsd_init(void) { return KERN_SUCCESS; }
int audio_remoteio_init(void) { return KERN_SUCCESS; }
uint64_t _mach_absolute_time(void) { struct timespec t; assert(!clock_gettime(CLOCK_MONOTONIC,&t)); return t.tv_sec*1000000000ULL+t.tv_nsec; }
int _mach_timebase_info(uint32_t *t) { t[0]=t[1]=1; return 0; }
int _mach_vm_allocate(uint32_t task,uint64_t *a,uint64_t n,int flags) {
    (void)task;(void)flags; *a=(uintptr_t)calloc(1,n); return !*a;
}
int _mach_vm_deallocate(uint32_t task,uint64_t a,uint64_t n) { (void)task;(void)n;free((void *)(uintptr_t)a);return 0; }
const char *lsk_getenv(const char *name) { return getenv(name); }
static void *work(void *arg) { (void)arg; tb_worker(); return NULL; }
int tb_start_worker(void) { pthread_t t;return !pthread_create(&t,NULL,work,NULL) && !pthread_detach(t); }

enum { FIXTURE_DATA=20491, INLINE=6172, MESSAGE_CAP=32768, RCV_OPTS=MACH_RCV_MSG|MACH_RCV_TIMEOUT|(4u<<24) };
static mach_port_t receiver(void) { mach_port_t r;assert(!ipc_port_allocate(0,MACH_PORT_RIGHT_RECEIVE,&r));return r; }
static void receive(mach_port_t p, uint8_t *m, uint32_t cap) {
    uint64_t name=(uint64_t)p<<32;
    uint32_t initial=cap>4096 ? 4096 : cap;
    int kr=ipc_msg2(m,RCV_OPTS|MACH_RCV_LARGE,0,0,0,name,initial,12000);
    if (kr==MACH_RCV_TOO_LARGE) {
        uint32_t needed=((mach_msg_header_t *)m)->msgh_size;
        assert(needed>initial && needed<=cap);
        kr=ipc_msg2(m,RCV_OPTS,0,0,0,name,needed,0);
    }
    assert(!kr);
}
static mach_port_t bootstrap(unsigned routine, const char *name) {
    uint8_t m[512] __attribute__((aligned(8)));
    mach_msg_header_t *h=(void *)m;
    mach_port_t r=receiver();
    xw_builder b;
    assert(!xw_builder_init(&b,m+sizeof(*h),sizeof(m)-sizeof(*h)) && !xw_dict_begin(&b));
    assert(!xw_dict_add_string(&b,"name",name) && !xw_dict_add_uint64(&b,"type",6) &&
           !xw_dict_add_uint64(&b,"handle",0) && !xw_dict_add_uint64(&b,"flags",0) && !xw_dict_end(&b));
    *h=(mach_msg_header_t){.msgh_size=sizeof(*h)+b.len,.msgh_bits=MACH_MSGH_BITS(19,21),
        .msgh_remote_port=0x203,.msgh_local_port=r,.msgh_id=XW_MSGH_ID_XPC|routine};
    assert(!ipc_msg(m,MACH_SEND_MSG,h->msgh_size,0,0,0,0,NULL,0));
    receive(r,m,sizeof(m));
    xw_envelope env;
    assert(!xw_envelope_parse(h,h->msgh_size,&env));
    ipc_port_destroy(0,r);
    if (!env.ndescs) {
        xw_reader rd;
        xw_value error;
        assert(!xw_reader_init(&rd,env.payload,env.payload_len,NULL,0));
        assert(!xw_dict_find(&rd,"error",&error) && error.type==XW_TYPE_INT64 && error.i64==124);
        return MACH_PORT_NULL;
    }
    assert(env.ndescs==1);
    return (mach_port_t)env.descs[0].obj;
}

/* Test a service error and an evaluated rejection. Padding after an OOL
 * data value can be longer than the absent data itself; the amount left in
 * the dictionary cannot distinguish it from inline data. */
static void fixture(struct tb_frame *f,int request,unsigned token,unsigned form) {
    static const uint8_t pad[INLINE]={0xaf};
    xw_builder b;
    assert(!xw_builder_init(&b,f->bytes,TB_MAX) && !xw_dict_begin(&b));
    if (request) assert(!xw_dict_add_uint64(&b,"operation",8));
    else if (form) assert(!xw_dict_add_int64(&b,"result",5));
    else assert(!xw_dict_add_dict_begin(&b,"error") && !xw_dict_add_string(&b,"domain","NSOSStatusErrorDomain") &&
                !xw_dict_add_int64(&b,"code",-4) && !xw_dict_end(&b));
    assert(!xw_dict_add_uint64(&b,"fixture-token",token));
    if (form>=2) {
        assert(!xw_dict_add_data_ool(&b,"fixture-memory",FIXTURE_DATA,1,17));
        assert(!xw_dict_add_data(&b,"padding-a",pad,INLINE) && !xw_dict_add_data(&b,"padding-b",pad,INLINE) &&
               !xw_dict_add_data(&b,"padding-c",pad,INLINE));
    }
    assert(!xw_dict_add_data(&b,"fixture-padding",pad,INLINE) && !xw_dict_end(&b));
    f->count=b.ndescs; f->cpx=b.len; f->msgid=request ? TB_CALL : XW_MSGH_ID_XPC_REPLY; f->ool=form&1;
    assert(tb_inspect(f,request));
    if (f->count) memset(f->bytes+f->cpx,(uint8_t)token,FIXTURE_DATA);
}
static void submit_native(struct tb_frame *f,mach_msg_header_t header) {
    uint8_t m[MESSAGE_CAP] __attribute__((aligned(8)));
    mach_msg_header_t *h=(void *)m;
    *h=header; h->msgh_id=f->msgid;
    h->msgh_size=sizeof(*h)+(f->count||f->ool ? 4 : 0)+12*f->count+(f->ool ? 16 : f->cpx);
    assert(h->msgh_size<=sizeof(m) && tb_materialize(f,h));
    if (f->count||f->ool) h->msgh_bits|=MACH_MSGH_BITS_COMPLEX;
    uint64_t bits_size=((uint64_t)h->msgh_size<<32)|h->msgh_bits;
    uint64_t ports=((uint64_t)h->msgh_local_port<<32)|h->msgh_remote_port;
    uint64_t msgid=(uint64_t)f->msgid<<32;
    assert(!ipc_msg2(h,MACH_SEND_MSG,bits_size,ports,msgid,f->count+f->ool,0,0));
}
static uint32_t audit(const mach_msg_header_t *h,uint32_t uid) {
    const uint32_t *w=(const void *)((const uint8_t *)h+((h->msgh_size+3)&~3u));
    assert(w[1]==60 && w[3]==uid && w[4]==uid && w[5]==uid && w[6]==uid && w[7]==uid && w[8]==uid && w[9]==uid);
    assert(w[0]==0 && w[10]>1 && !w[11] && w[12]==1);
    fprintf(stderr,"audit uid=%u pid=%u\n",uid,w[10]);
    return w[10];
}
#ifdef TB_HOST_DAEMON
int main(int argc,char **argv) {
    (void)argv;
    assert(getuid()==282 && getgid()==282);
    alarm(40);
    assert(!daemons_init());
    assert(!bootstrap(LAUNCHD_ROUTINE_XPC_LOOKUP, DNSSD_SERVICE_NAME));
    mach_port_t listener=bootstrap(LAUNCHD_ROUTINE_XPC_CHECKIN,"com.apple.trustd");
    assert(listener);
    uint8_t m[MESSAGE_CAP] __attribute__((aligned(8)));
    /* Intentionally leave the connection receive right in transit. */
    while (!ipc_port_peek_size(listener)) usleep(1000);
    usleep(25000);
    receive(listener,m,sizeof(m));
    mach_msg_header_t *h=(void *)m;
    assert(h->msgh_id==0x77303074 && h->msgh_size==52 && h->msgh_local_port==listener);
    assert(h->msgh_bits==(MACH_MSGH_BITS_COMPLEX|MACH_MSGH_BITS(0,MACH_MSG_TYPE_PORT_SEND)));
    uint32_t pid=audit(h,501);
    mach_port_t conn=((mach_msg_port_descriptor_t *)(m+28))->name;
    uint64_t policy;
    assert(!ipc_port_is_connection_for_service(ipc_task_self(),conn,listener,&policy) && policy==0);
    for (unsigned i=0;i<4;++i) {
        receive(conn,m,sizeof(m));
        assert(audit(h,501)==pid && h->msgh_remote_port && MACH_MSGH_BITS_REMOTE(h->msgh_bits)==18);
        assert(h->msgh_local_port==conn && MACH_MSGH_BITS_LOCAL(h->msgh_bits)==MACH_MSG_TYPE_PORT_SEND);
        if (argc>1) _exit(70); /* daemon dies holding the app request */
        mach_port_t once=h->msgh_remote_port; h->msgh_remote_port=0;
        struct tb_frame *f=tb_alloc(), *expected=tb_alloc();
        assert(f && expected && tb_flatten(h,f,1));
        unsigned form=f->ool+2*f->count;
        fixture(expected,1,form+11,form);
        assert(f->total==expected->total && !memcmp(f->bytes,expected->bytes,f->total));
        fixture(f,0,form+11,form);
        submit_native(f,(mach_msg_header_t){.msgh_remote_port=once,.msgh_bits=MACH_MSG_TYPE_MOVE_SEND_ONCE});
        tb_free(expected);tb_free(f);
    }
    /* Keep the native daemon alive until the supervisor closes the test. */
    pause(); return 0;
}
#else
typedef union { uint8_t bytes[512]; mach_msg_header_t h; } message;
#include "dnssd_client.h"

static void check_dns(mach_port_t dest) {
    mach_port_t endpoint, ack=receiver();
    mach_port_t connection=dnssd_client_handshake(dest,&endpoint);
    submit_start(connection,ack); /* send immediately, even if w00t is still queued */
    received(ack,0);
    received(endpoint,1);
    assert(!ipc_port_deallocate(0,connection) && !ipc_port_deallocate(0,dest));
    assert(!ipc_port_destroy(0,ack) && !ipc_port_destroy(0,endpoint));
    puts("client: stock DNS-SD returned localhost A before trust exchange");
}

static mach_port_t client_conn;
static int failure, check_pending;
static void *client_request(void *arg) {
    unsigned form=(uintptr_t)arg;
    mach_port_t r=receiver(), reply=r;
    int disp=MACH_MSG_TYPE_MAKE_SEND_ONCE;
    if (form&1) { assert(!ipc_port_extract_right(0,r,disp,&reply,&disp)); assert(disp==18); }
    struct tb_frame *f=tb_alloc(), *expected=tb_alloc();
    assert(f && expected);
    fixture(f,1,form+11,form);
    submit_native(f,(mach_msg_header_t){.msgh_remote_port=client_conn,.msgh_local_port=reply,.msgh_bits=MACH_MSGH_BITS(19,disp)});
    if (check_pending) {
        mach_port_status_t pending;
        uint32_t count=sizeof(pending)/4;
        assert(!ipc_port_get_attributes(0,r,MACH_PORT_RECEIVE_STATUS,&pending,&count));
        assert(pending.mps_sorights==1 && pending.mps_msgcount==0);
    }
    uint8_t m[MESSAGE_CAP] __attribute__((aligned(8)));
    mach_msg_header_t *h=(void *)m;
    receive(r,m,sizeof(m));
    assert(h->msgh_id==XW_MSGH_ID_XPC_REPLY && !h->msgh_remote_port && MACH_MSGH_BITS_LOCAL(h->msgh_bits)==18);
    if (!failure) assert(audit(h,282)!=(uint32_t)getpid());
    assert(tb_flatten(h,f,0));
    if (failure) tb_error(expected); else fixture(expected,0,form+11,form);
    assert(f->ool==expected->ool && f->count==expected->count && f->total==expected->total &&
           !memcmp(f->bytes,expected->bytes,f->total));
    mach_port_status_t st;uint32_t cnt=sizeof(st)/4;
    assert(!ipc_port_get_attributes(0,r,MACH_PORT_RECEIVE_STATUS,&st,&cnt) && !st.mps_sorights && !st.mps_msgcount);
    ipc_port_destroy(0,r);tb_free(f);tb_free(expected);return NULL;
}
static void send_local_reject(uint64_t op, int with_audit_token) {
    mach_port_t r=receiver();
    struct tb_frame *f=tb_alloc(), *expected=tb_alloc();
    assert(f && expected);
    xw_builder b;
    assert(!xw_builder_init(&b,f->bytes,TB_MAX) && !xw_dict_begin(&b));
    assert(!xw_dict_add_uint64(&b,"operation",op));
    if (op!=8) {
        assert(!xw_dict_add_string(&b,"eventName","com.apple.security.tls") &&
               !xw_dict_add_dict_begin(&b,"eventAttributes") && !xw_dict_end(&b));
    }
    if (with_audit_token) {
        static const uint8_t tok[32]={1};
        assert(!xw_dict_add_data(&b,"auditToken",tok,sizeof(tok)));
    }
    assert(!xw_dict_end(&b));
    f->count=0; f->ool=0; f->cpx=b.len; f->total=b.len; f->msgid=TB_CALL;
    assert(!tb_inspect(f,1));
    assert(tb_unsupported_op(f)==(op!=8 && !with_audit_token));
    submit_native(f,(mach_msg_header_t){.msgh_remote_port=client_conn,.msgh_local_port=r,
        .msgh_bits=MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND,MACH_MSG_TYPE_MAKE_SEND_ONCE)});
    uint8_t m[MESSAGE_CAP] __attribute__((aligned(8)));
    mach_msg_header_t *h=(void *)m;
    receive(r,m,sizeof(m));
    assert(h->msgh_id==XW_MSGH_ID_XPC_REPLY && !h->msgh_remote_port && MACH_MSGH_BITS_LOCAL(h->msgh_bits)==18);
    assert(tb_flatten(h,f,0));
    tb_error(expected);
    assert(f->ool==expected->ool && f->count==expected->count && f->total==expected->total &&
           !memcmp(f->bytes,expected->bytes,f->total));
    mach_port_status_t st;uint32_t cnt=sizeof(st)/4;
    assert(!ipc_port_get_attributes(0,r,MACH_PORT_RECEIVE_STATUS,&st,&cnt) && !st.mps_sorights && !st.mps_msgcount);
    ipc_port_destroy(0,r);tb_free(f);tb_free(expected);
}
int main(int argc,char **argv) {
    const char *mode=argc>1 ? argv[1] : NULL;
    int unsupported_op=mode && !strcmp(mode,"unsupported-op");
    int audit_token=mode && !strcmp(mode,"audit-token");
    failure=mode && !unsupported_op;
    check_pending=mode && !strcmp(mode,"timeout");
    alarm(30);
    assert(getuid()==501 && getgid()==501);
    assert(!daemons_init());
    mach_port_t dns=bootstrap(LAUNCHD_ROUTINE_XPC_LOOKUP,DNSSD_SERVICE_NAME);
    if (tb_equal(getenv("IOSWINE_NO_DNSSD"), "1")) assert(!dns);
    else { assert(dns); check_dns(dns); }
    mach_port_t service=bootstrap(LAUNCHD_ROUTINE_XPC_LOOKUP,"com.apple.trustd");
    assert(service);
    mach_port_options_t opts={.flags=0x283f,.mpl={6},.service_port_name=service};
    assert(!ipc_port_construct(0,&opts,0,&client_conn));
    struct { mach_msg_base_t b; mach_msg_port_descriptor_t a,e; } w={
        .b={{.msgh_bits=MACH_MSGH_BITS_COMPLEX|19,.msgh_size=sizeof(w),.msgh_remote_port=service,.msgh_id=0x77303074},{2}},
        .a={.name=client_conn,.disposition=16},.e={.name=receiver(),.disposition=20}};
    assert(!ipc_msg(&w,MACH_SEND_MSG,sizeof(w),0,0,0,0,NULL,0));
    if (unsupported_op) {
        struct tb_frame *valid=tb_alloc();
        assert(valid);
        fixture(valid,1,11,0);
        assert(tb_inspect(valid,1) && !tb_unsupported_op(valid));
        tb_free(valid);
        send_local_reject(0x71,0); /* SecTrustReportNetworkingAnalytics */
        client_request(0);         /* follow-up op 8 still succeeds through daemon */
        puts("client: unsupported op 0x71 rejected locally without touching daemon; op 8 succeeded");
        return 0;
    }
    if (audit_token) {
        send_local_reject(8,1);
        send_local_reject(0x71,1);
        puts("client: auditToken requests rejected locally as service errors");
        return 0;
    }
    client_request(0);
    if (!failure) {
        pthread_t t[3];
        for (unsigned i=0;i<3;i++) assert(!pthread_create(t+i,NULL,client_request,(void *)(uintptr_t)(i+1)));
        for (unsigned i=0;i<3;i++) assert(!pthread_join(t[i],NULL));
    }
    puts(failure ? "client: transport failure produced only OSStatus/-4" : "client: four matching replies, send-once rights consumed");
    return 0;
}
#endif
