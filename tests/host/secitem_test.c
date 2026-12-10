/* Security client wire fixture. Only bootstrap port allocation/registration
 * are stubbed. All SecItem calls go through the real svchost Mach dispatcher,
 * XPC reader, DER parser, and Linux filesystem. Data are dummy values. */
#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <pthread.h>
#include <unistd.h>
#include "container.h"
#include "secitem.h"
#include "svchost.h"

#ifdef SECITEM_REAL_IPC
uint8_t *secitem_ipc_exchange(mach_msg_header_t *req, uint32_t *n);
#else
int g_ipc_trace;
const char *lsk_getenv(const char *s) { return getenv(s); }
uint32_t _getuid(void) { return 501; }
mach_port_name_t ipc_task_self(void) { return 1; }
mach_port_name_t ipc_mach_reply_port(void) { return 0x400; }
mach_port_name_t ipc_svchost_port_create(void) { return 0x300; }
struct ipc_port *ipc_port_from_name(mach_port_name_t p) { (void)p; return NULL; }
int ipc_port_deallocate(mach_port_t t, mach_port_name_t p) { (void)t; (void)p; return 0; }
int ipc_port_destroy(mach_port_t t, mach_port_name_t p) { (void)t; (void)p; abort(); }

int ipc_msg(void *m, uint64_t opts, uint32_t sent, uint32_t cap, mach_port_name_t r,
            uint32_t timeout, mach_port_name_t notify, void *scatter, uint32_t scatter_size) {
    (void)opts; (void)r; (void)timeout; (void)notify; (void)scatter; (void)scatter_size;
    xw_envelope env;
    xw_reader rd;
    xw_value name;
    assert(!xw_envelope_parse(m, sent, &env) && env.id == 0x100000cc && env.ndescs == 1);
    assert(!xw_reader_init(&rd, env.payload, env.payload_len, env.descs, env.ndescs));
    assert(!xw_dict_find(&rd, "name", &name) && !strcmp((const char *)name.ptr, "com.apple.securityd"));
    uint8_t bytes[64];
    xw_builder b;
    uint32_t n;
    assert(!xw_builder_init(&b, bytes, sizeof(bytes)) && !xw_dict_begin(&b));
    assert(!xw_dict_add_int64(&b, "error", 0) && !xw_dict_end(&b));
    assert(!xw_envelope_build_reply(&env, m, cap, bytes, b.len, NULL, 0, &n));
    return 0;
}
#endif

static const char *g_test_bundle_id = NULL;
static const char *g_test_ent_xml = NULL;

const char *lsd_main_bundle_id(void) { return g_test_bundle_id; }

int lsd_csops_self(int pid, uint32_t ops, void *useraddr, size_t usersize,
                   const void *token, int *err_out) {
    (void)pid; (void)token;
    if (!g_test_ent_xml || ops != 7u) return 0;
    size_t xml_len = strlen(g_test_ent_xml);
    uint32_t blen = (uint32_t)(8u + xml_len);
    uint8_t hdr[8] = {
        0xfa, 0xde, 0x71, 0x71,
        (uint8_t)(blen >> 24), (uint8_t)(blen >> 16), (uint8_t)(blen >> 8), (uint8_t)blen
    };
    if (!useraddr || usersize < 8u) { *err_out = 34; return 1; }
    if (usersize < blen) {
        memcpy(useraddr, hdr, 8u);
        *err_out = 34;
        return 1;
    }
    memcpy(useraddr, hdr, 8u);
    memcpy((uint8_t *)useraddr + 8u, g_test_ent_xml, xml_len);
    *err_out = 0;
    return 1;
}

typedef struct { uint8_t p[16384]; size_t n; } blob;
typedef struct { const char *key; unsigned tag; const void *p; size_t n; } attr;
#define S(key,s) (attr){key,12,s,strlen(s)}
#define D(key,p,n) (attr){key,4,p,n}
#define B(key) (attr){key,1,"\1",1}
#define I(key,v) (attr){key,2,v,1}
#define DICT(...) dict((attr[]){__VA_ARGS__, {0}})
static const uint8_t original[] = {0, 0xfe, 0, 1}, changed[] = {0xff, 0x80, 0, 3, 0};
#define BYTES(b) D("v_Data", b, sizeof(b))
#define PASSWORD S("class","genp"), S("acct","úser"), S("svce","dummy"), S("agrp","shared.string")

static void put(blob *b, const void *p, size_t n) {
    assert(n <= sizeof(b->p) - b->n);
    memcpy(b->p + b->n, p, n);
    b->n += n;
}

static blob tlv(unsigned tag, const void *p, size_t n) {
    blob b = {.p = {tag}, .n=1};
    assert(n <= 65535);
    if (n > 255) { b.p[b.n++] = 0x82; b.p[b.n++] = (uint8_t)(n >> 8); }
    else if (n > 127) b.p[b.n++] = 0x81;
    b.p[b.n++] = (uint8_t)n;
    put(&b, p, n);
    return b;
}

static int der_order(const void *av, const void *bv) {
    const blob *a = av, *b = bv;
    int c = memcmp(a->p, b->p, a->n < b->n ? a->n : b->n);
    return c ? c : (int)a->n - (int)b->n;
}

static blob dict(const attr *attrs) {
    blob pairs[12], content = {0};
    size_t i = 0;
    for (; attrs[i].key; ++i) {
        assert(i < sizeof(pairs)/sizeof(*pairs));
        blob key = tlv(12, attrs[i].key, strlen(attrs[i].key));
        blob val = tlv(attrs[i].tag, attrs[i].p, attrs[i].n);
        put(&key, val.p, val.n);
        pairs[i] = tlv(0x30, key.p, key.n);
    }
    qsort(pairs, i, sizeof(*pairs), der_order);
    for (size_t j = 0; j < i; ++j) put(&content, pairs[j].p, pairs[j].n);
    return tlv(0x31, content.p, content.n);
}

enum { SIGNED_OP = 1, OMIT_OP = 2, WRONG_QUERY_TYPE = 4, DOUBLE_QUERY = 8, EXTRA_KEY = 16 };
static blob call_with_cap(unsigned op, const blob *query, const blob *changes, unsigned bad,
                          int expected, size_t reply_cap) {
    _Alignas(8) uint8_t req[9216], direct[SECITEM_INLINE_REPLY_MAX];
    uint8_t *rep = direct;
    mach_msg_header_t *h = (void *)req;
    xw_builder b;
    assert(!xw_builder_init(&b, req+sizeof(*h), sizeof(req)-sizeof(*h)) && !xw_dict_begin(&b));
    if (bad & SIGNED_OP) assert(!xw_dict_add_int64(&b,"operation",op));
    else if (!(bad & OMIT_OP)) assert(!xw_dict_add_uint64(&b,"operation",op));
    if (bad & WRONG_QUERY_TYPE) assert(!xw_dict_add_string(&b,"query","not DER"));
    else if (query) assert(!xw_dict_add_data(&b,"query",query->p,query->n));
    if (bad & DOUBLE_QUERY) assert(!xw_dict_add_data(&b,"query",query->p,query->n));
    if (changes) assert(!xw_dict_add_data(&b,"attributesToUpdate",changes->p,changes->n));
    if (bad & EXTRA_KEY) assert(!xw_dict_add_string(&b,"home","someone-else"));
    assert(!xw_dict_end(&b));
    *h = (mach_msg_header_t){.msgh_id=0x40000000, .msgh_bits=MACH_MSGH_BITS(19,21),
        .msgh_size=sizeof(*h)+b.len,.msgh_remote_port=svchost_lookup_port("com.apple.securityd"),.msgh_local_port=0x432};
    assert(h->msgh_remote_port);
    uint32_t n;
#ifdef SECITEM_REAL_IPC
    if (!reply_cap) rep = secitem_ipc_exchange(h, &n);
    else
#endif
    {
        if (!reply_cap) reply_cap = sizeof(direct);
        assert(reply_cap <= sizeof(direct));
        assert(svchost_process_msg(h, h->msgh_size, rep, reply_cap, &n) == 1);
        assert(n <= reply_cap);
    }
    xw_envelope env;
    xw_reader rd;
    xw_value root, v, domain, code;
    assert(!xw_envelope_parse(rep,n,&env) && env.id == 0x20000000 && !env.ndescs);
    if (rep == direct) assert(env.remote == 0x432);
    assert(!xw_reader_init(&rd,env.payload,env.payload_len,NULL,0));
    assert(!xw_reader_root(&rd,&root) && root.type == XW_TYPE_DICTIONARY);
    int actual = 0;
    if (!xw_dict_find(&rd,"error",&v)) {
        assert(v.type == XW_TYPE_DICTIONARY && !xw_dict_find_v(&v,"domain",&domain));
        assert(domain.type == XW_TYPE_STRING && !strcmp((const char *)domain.ptr,"NSOSStatusErrorDomain"));
        assert(!xw_dict_find_v(&v,"code",&code) && code.type == XW_TYPE_INT64 && code.i64 < 0);
        actual = (int)code.i64;
    }
    if (actual != expected) { fprintf(stderr,"op %u got %d expected %d\n",op,actual,expected); abort(); }
    blob result = {0};
    if (!xw_dict_find(&rd,"status",&v)) {
        assert(!actual && v.type == XW_TYPE_DATA && v.ptr);
        put(&result,v.ptr,v.len);
    }
    assert(root.body[0] == !!(result.n || actual)); /* no spurious success/error keys */
    if (rep != direct) free(rep);
    return result;
}

static blob call(unsigned op, const blob *query, const blob *changes, unsigned bad, int expected) {
    return call_with_cap(op, query, changes, bad, expected, 0);
}

static blob run(unsigned op, blob q, int expected) { return call(op,&q,NULL,0,expected); }
static void bytes_equal(blob a, blob b) { assert(a.n == b.n && !memcmp(a.p,b.p,a.n)); }
static void expect_persisted(void) {
    bytes_equal(run(1,DICT(PASSWORD,B("r_Data"),B("r_Attributes")),0), DICT(PASSWORD,BYTES(changed)));
}

static void malformed(void) {
    blob q = DICT(PASSWORD), change = DICT(BYTES(changed));
    for (unsigned flag=1; flag <= EXTRA_KEY; flag *= 2) call(0,&q,NULL,flag,-50);
    call(0,NULL,NULL,0,-50);
    call(2,&q,NULL,0,-50);
    call(3,&q,&change,0,-50);
    run(42,q,-50);
    run(0,DICT(S("class","bogus")),-50);
    run(0,DICT(PASSWORD,S("acct","duplicate")),-50);
    run(0,DICT(PASSWORD,S("v_Data","wrong type")),-50);
    run(1,DICT(PASSWORD,S("m_Limit","bogus")),-50);
    run(1,DICT(PASSWORD,S("home","/elsewhere")),-50);
    run(0,DICT(PASSWORD,B("sync")),-50);
    run(0,DICT(PASSWORD,S("sync","syna")),-50);
    run(0,DICT(PASSWORD,S("pdmn","akpu")),-50);
    run(0,DICT(S("class","genp"),S("acct","\xc0\xaf")),-50);
    run(0,DICT(PASSWORD,(attr){"r_Data",1,"\2",1}),-50);
    blob broken = {.p="bplist00",.n=8};
    run(0,broken,-50);
    broken = (blob){.p={0x31,0x80,0,0},.n=4}; run(0,broken,-50);
    broken = (blob){.p={0x31,0x81,1,7},.n=4}; run(0,broken,-50);
    broken = q; --broken.n; run(0,broken,-50);
    broken = q; broken.p[broken.n++] = 0; run(0,broken,-50);
    broken = q; broken.p[2] = 0x31; run(0,broken,-50);
    /* Literal independent 23G90 DER fixture: {class:"genp"}. */
    const blob golden = {.p={0x31,0x0f,0x30,0x0d,0x0c,5,'c','l','a','s','s',0x0c,4,'g','e','n','p'},.n=17};
    bytes_equal(DICT(S("class","genp")),golden);
    run(1,golden,-25300);
}

static void metadata(void) {
    /* Blob columns retain their wire type, but can match by bytes.
     * Access groups stay string-only. Routing/return options are not stored. */
    const attr no_ref = {"r_PersistentRef", 1, "\0", 1};
    blob labeled = DICT(PASSWORD, D("labl","label",5), D("gena","tag",3));
    run(0, DICT(PASSWORD, D("labl","label",5), D("gena","tag",3), B("nleg"), no_ref), 0);
    bytes_equal(run(1, DICT(PASSWORD, S("labl","label"), S("gena","tag"),
                            B("nleg"), no_ref, B("r_Attributes")), 0), labeled);
    run(1, DICT(S("class","genp"), D("agrp","shared.string",13)), -50);
    run(1, DICT(PASSWORD, B("r_PersistentRef")), -50);
    run(1, DICT(PASSWORD, B("sync")), -25300);
    run(3, DICT(PASSWORD, B("sync")), -25300);
    run(3, DICT(PASSWORD, B("nleg")), 0);

    const char *classes[] = {"cert","keys","idnt"}, *ids[] = {"slnr","atag","issr"};
    for (size_t i=0; i<3; ++i) {
        blob item = DICT(S("class",classes[i]),D(ids[i],"\0\xff",2),S("labl","metadata"));
        run(0,item,0); run(0,item,-25299);
        bytes_equal(run(1,DICT(S("class",classes[i]),B("r_Attributes")),0),item);
        run(3,item,0);
    }
#define INTERNET S("class","inet"), S("acct","A"), S("srvr","example.test"), S("ptcl","htps"), I("port","\x50")
    blob a = DICT(INTERNET,S("path","/a"),BYTES(original));
    blob b = DICT(INTERNET,S("path","/b"),BYTES(changed));
    bytes_equal(run(0,DICT(INTERNET,S("path","/a"),BYTES(original),B("r_Data"),B("r_Attributes")),0),a);
    run(0,b,0); run(0,b,-25299);
    blob change = DICT(S("path","/a"));
    blob any = DICT(S("class","inet"));
    call(2,&any,&change,0,-25299); /* conflicting multi-update is all-or-nothing */
    blob first = tlv(4,original,sizeof(original)), second = tlv(4,changed,sizeof(changed));
    bytes_equal(run(1,DICT(INTERNET,B("r_Data"),S("m_Limit","m_LimitOne")),0),first);
    bytes_equal(run(1,DICT(INTERNET,B("r_Data"),I("m_Limit","\1")),0),first);
    put(&first,second.p,second.n);
    bytes_equal(run(1,DICT(INTERNET,B("r_Data"),S("m_Limit","m_LimitAll")),0),tlv(0x30,first.p,first.n));
    bytes_equal(run(1,DICT(INTERNET,B("r_Data"),I("m_Limit","\2")),0),tlv(0x30,first.p,first.n));
    run(1,DICT(INTERNET,I("m_Limit","\0")),-25300);
    run(3,any,0); run(3,any,-25300);
}

/* OAuth SDK patterns: AppAuth/GTMAppAuth, GoogleSignIn, Auth0, KeychainAccess,
 * Firebase. Tokens are dummies. */
static void oauth(void) {
#define TOKEN S("class","genp"), S("svce","auth.example"), S("acct","session")
    static const char *const pdmn[] = {"ak","ck","dk","aku","cku","dku"};
    for (size_t i=0; i<6; ++i) {
        run(0,DICT(TOKEN,S("pdmn",pdmn[i]),B("nleg"),(attr){"sync",1,"\0",1},BYTES(original)),0);
        bytes_equal(run(1,DICT(TOKEN,B("nleg"),S("sync","syna"),S("m_Limit","m_LimitOne"),B("r_Data")),0),
                    tlv(4,original,sizeof(original)));
        run(3,DICT(TOKEN,B("nleg"),S("sync","syna")),0);
    }
    /* Default-group item, later queried with the app's explicit group. */
    run(0,DICT(TOKEN,BYTES(original)),0);
    bytes_equal(run(1,DICT(TOKEN,S("agrp","TEAM.com.example.app"),B("nleg"),B("r_Data")),0),
                tlv(4,original,sizeof(original)));
    run(0,DICT(TOKEN,S("agrp","TEAM.com.example.app"),BYTES(changed)),-25299);
    /* Atomic data + metadata update, as AppAuth's refresh-token rotation. */
    blob q = DICT(TOKEN,S("agrp","TEAM.com.example.app"),B("nleg"));
    blob change = DICT(BYTES(changed),S("labl","refreshed"),S("icmt","c"),D("gena","g",1),S("desc","d"));
    call(2,&q,&change,0,0);
    bytes_equal(run(1,DICT(TOKEN,B("r_Attributes"),B("r_Data")),0),
                DICT(TOKEN,BYTES(changed),S("labl","refreshed"),S("icmt","c"),D("gena","g",1),S("desc","d")));
    run(3,q,0); run(1,DICT(TOKEN),-25300);
    /* Explicit groups stay distinct (app group shared vs private). */
    run(0,DICT(TOKEN,S("agrp","TEAM.shared"),BYTES(original)),0);
    run(0,DICT(TOKEN,S("agrp","TEAM.private"),BYTES(changed)),0);
    bytes_equal(run(1,DICT(TOKEN,S("agrp","TEAM.private"),B("r_Data")),0),tlv(4,changed,sizeof(changed)));
    run(3,DICT(TOKEN),0); run(1,DICT(TOKEN),-25300);
    /* Unsupported protections fail loudly, never downgrade silently. */
    run(0,DICT(TOKEN,S("pdmn","akpu"),BYTES(original)),-50);
    run(0,DICT(TOKEN,D("accc","\0",1),BYTES(original)),-50);
    run(1,DICT(TOKEN,B("r_Ref")),-50);
    /* Symmetric/app-tagged key material (kSecClassKey with application tag). */
    blob key = DICT(S("class","keys"),D("atag","com.example.key",15),S("kcls","2"),BYTES(original));
    run(0,key,0);
    bytes_equal(run(1,DICT(S("class","keys"),D("atag","com.example.key",15),B("r_Data")),0),tlv(4,original,sizeof(original)));
    run(3,key,0);
#undef TOKEN
}

/* Firebase, AppAuth and the app itself hit SecItem from several queues. */
static void *token_thread(void *arg) {
    unsigned i = (unsigned)(uintptr_t)arg;
    char account[24]; snprintf(account,sizeof(account),"thread-%u",i);
    blob q = DICT(S("class","genp"),S("acct",account),B("nleg"));
    blob change = DICT(BYTES(changed));
    for (unsigned round=0; round<8; ++round) {
        run(0,DICT(S("class","genp"),S("acct",account),B("nleg"),BYTES(original)),0);
        call(2,&q,&change,0,0);
        bytes_equal(run(1,DICT(S("class","genp"),S("acct",account),B("r_Data")),0),tlv(4,changed,sizeof(changed)));
        run(3,q,0);
    }
    return NULL;
}

static void concurrent_threads(void) {
    pthread_t t[6];
    for (unsigned i=0; i<6; ++i) assert(!pthread_create(&t[i],NULL,token_thread,(void *)(uintptr_t)i));
    for (unsigned i=0; i<6; ++i) assert(!pthread_join(t[i],NULL));
}

/* Cross the former 256 KiB store limit with valid inline requests. Keep
 * the snapshot live across independent writers; verify exact response bytes
 * and distinguish the transport limit from snapshot or DER corruption. */
static void *large_store_writer(void *arg) {
    unsigned worker = (unsigned)(uintptr_t)arg;
    uint8_t bytes[3000];
    char account[24];
    for (unsigned i = 0; i < 16; ++i) {
        unsigned id = worker * 16 + i;
        memset(bytes, id, sizeof(bytes));
        snprintf(account, sizeof(account), "large-%u", id);
        run(0, DICT(S("class","genp"),S("svce","large"),S("acct",account),BYTES(bytes)), 0);
        bytes_equal(run(1, DICT(S("class","genp"),S("svce","large"),S("acct",account),B("r_Data")), 0),
                    tlv(4, bytes, sizeof(bytes)));
    }
    return NULL;
}

static void large_store(void) {
    uint8_t edge[961] = {0};
    blob edge_query = DICT(S("class","genp"),S("acct","edge"),B("r_Data"));
    for (size_t n = 960; n <= 961; ++n) {
        run(0, DICT(S("class","genp"),S("acct","edge"),D("v_Data",edge,n)), 0);
        bytes_equal(run(1, edge_query, 0), tlv(4, edge, n));
        run(3, DICT(S("class","genp"),S("acct","edge")), 0);
    }
    pthread_t workers[6];
    for (unsigned i = 0; i < 6; ++i)
        assert(!pthread_create(&workers[i], NULL, large_store_writer, (void *)(uintptr_t)i));
    for (unsigned i = 0; i < 6; ++i) assert(!pthread_join(workers[i], NULL));
    bytes_equal(run(1, DICT(S("class","genp"),S("svce","large"),S("acct","large-95"),B("r_Attributes")), 0),
                DICT(S("class","genp"),S("svce","large"),S("acct","large-95")));
    uint8_t bytes[3000];
    for (unsigned i = 0; i < 96; ++i) {
        char account[24];
        snprintf(account, sizeof(account), "large-%u", i);
        memset(bytes, i, sizeof(bytes));
        blob q = DICT(S("class","genp"),S("svce","large"),S("acct",account),B("r_Data"));
        bytes_equal(call(1, &q, NULL, 0, 0), tlv(4, bytes, sizeof(bytes)));
    }
    blob q = DICT(S("class","genp"),S("svce","large"),B("r_Data"),S("m_Limit","m_LimitAll"));
    call(1, &q, NULL, 0, -25301);
    run(3, DICT(S("class","genp"),S("svce","large")), 0);

    /* Five 3272-byte values + five DER data headers + array header = 16384. */
    uint8_t part[3273];
    blob entries = {0};
    for (unsigned i = 0; i < 5; ++i) {
        char account[] = {(char)('a' + i), 0};
        memset(part, i + 1, sizeof(part));
        run(0, DICT(S("class","genp"),S("svce","limit"),S("acct",account),D("v_Data",part,3272)), 0);
        blob encoded = tlv(4, part, 3272);
        put(&entries, encoded.p, encoded.n);
    }
    q = DICT(S("class","genp"),S("svce","limit"),B("r_Data"),S("m_Limit","m_LimitAll"));
    bytes_equal(call(1, &q, NULL, 0, 0), tlv(0x30, entries.p, entries.n));
    blob last = DICT(S("class","genp"),S("svce","limit"),S("acct","e"));
    blob changes = DICT(BYTES(part));
    call(2, &last, &changes, 0, 0);
    call(1, &q, NULL, 0, -25301);
    run(3, DICT(S("class","genp"),S("svce","limit")), 0);
}

#define IG_KEY S("class","genp"), S("svce","com.burbn.instagram.auth"), S("acct","session")

static __attribute__((noinline)) void instagram_legacy_and_default(const char *home_a) {
    static const uint8_t d_fam[] = {'f','b','2'};
    assert(!container_set_home(home_a));
    /* Seed one legacy ungrouped row while no entitlements are active. */
    g_test_ent_xml = NULL;
    g_test_bundle_id = NULL;
    run(0, DICT(S("class","genp"), S("svce","legacy.svc"), S("acct","u"), BYTES(original)), 0);

    static const char ig_ent[] =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<plist version=\"1.0\"><dict>\n"
        "  <key>application-identifier</key><string>MH9GU2HNKQ.com.burbn.instagram</string>\n"
        "  <key>com.apple.security.application-groups</key><array>\n"
        "    <string>group.com.burbn.instagram</string>\n"
        "  </array>\n"
        "  <key>keychain-access-groups</key><array>\n"
        "    <string>MH9GU2HNKQ.com.burbn.instagram</string>\n"
        "    <string>MH9GU2HNKQ.com.facebook.family</string>\n"
        "    <string>MH9GU2HNKQ.com.burbn.*</string>\n"
        "  </array>\n"
        "</dict></plist>";
    g_test_ent_xml = ig_ent;
    g_test_bundle_id = "com.burbn.instagram";

    /* Legacy ungrouped row answers default-group query with materialized agrp,
     * does NOT falsely answer a different shared group query, and lets family coexist. */
    bytes_equal(run(1, DICT(S("class","genp"), S("svce","legacy.svc"), S("acct","u"),
                            S("agrp","MH9GU2HNKQ.com.burbn.instagram"), B("r_Attributes"), B("r_Data")), 0),
                DICT(S("class","genp"), S("svce","legacy.svc"), S("acct","u"),
                     S("agrp","MH9GU2HNKQ.com.burbn.instagram"), BYTES(original)));
    run(1, DICT(S("class","genp"), S("svce","legacy.svc"), S("acct","u"),
                S("agrp","MH9GU2HNKQ.com.facebook.family"), B("r_Data")), -25300);
    run(0, DICT(S("class","genp"), S("svce","legacy.svc"), S("acct","u"),
                S("agrp","MH9GU2HNKQ.com.burbn.instagram"), BYTES(changed)), -25299);
    run(0, DICT(S("class","genp"), S("svce","legacy.svc"), S("acct","u"),
                S("agrp","MH9GU2HNKQ.com.facebook.family"), BYTES(d_fam)), 0);
    run(3, DICT(S("class","genp"), S("svce","legacy.svc")), 0);
}

static __attribute__((noinline)) void instagram_shared_crud(void) {
    static const uint8_t d_def[] = {'i','g','1'}, d_fam[] = {'f','b','2'},
                         d_grp[] = {'g','r','3'}, d_ext[] = {'e','x','4'},
                         d_upd[] = {'u','p','5'};
    /* Default-group ADD (no agrp) stores and returns default agrp (TeamID discovery). */
    bytes_equal(run(0, DICT(IG_KEY, S("pdmn","ck"), BYTES(d_def), B("r_Attributes"), B("r_Data")), 0),
                DICT(IG_KEY, S("agrp","MH9GU2HNKQ.com.burbn.instagram"), S("pdmn","ck"), BYTES(d_def)));
    /* Duplicate with explicit default group or empty agrp returns -25299, never -34018. */
    run(0, DICT(IG_KEY, S("agrp","MH9GU2HNKQ.com.burbn.instagram"), BYTES(d_upd)), -25299);
    run(0, DICT(IG_KEY, S("agrp",""), BYTES(d_upd)), -25299);

    /* Shared Meta/Facebook family group, App Group keychain, and wildcard extension
     * group all coexist cleanly with the same svce/acct without -34018 or login loops. */
    run(0, DICT(IG_KEY, S("agrp","MH9GU2HNKQ.com.facebook.family"), S("pdmn","ck"), BYTES(d_fam)), 0);
    run(0, DICT(IG_KEY, S("agrp","group.com.burbn.instagram"), S("pdmn","cku"), BYTES(d_grp)), 0);
    run(0, DICT(IG_KEY, S("agrp","MH9GU2HNKQ.com.burbn.instagram.share"), S("pdmn","ck"), BYTES(d_ext)), 0);

    bytes_equal(run(1, DICT(IG_KEY, S("agrp","MH9GU2HNKQ.com.burbn.instagram"), B("r_Data")), 0),
                tlv(4, d_def, sizeof(d_def)));
    bytes_equal(run(1, DICT(IG_KEY, S("agrp","MH9GU2HNKQ.com.facebook.family"), B("r_Data")), 0),
                tlv(4, d_fam, sizeof(d_fam)));
    bytes_equal(run(1, DICT(IG_KEY, S("agrp","group.com.burbn.instagram"), B("r_Data")), 0),
                tlv(4, d_grp, sizeof(d_grp)));
    bytes_equal(run(1, DICT(IG_KEY, S("agrp","MH9GU2HNKQ.com.burbn.instagram.share"), B("r_Data")), 0),
                tlv(4, d_ext, sizeof(d_ext)));
}

static __attribute__((noinline)) void instagram_wildcard_update_and_isolation(const char *home_a, const char *home_b) {
    static const uint8_t d_def[] = {'i','g','1'}, d_grp[] = {'g','r','3'},
                         d_ext[] = {'e','x','4'}, d_upd[] = {'u','p','5'};
    /* Wildcard query matches matching prefix only (default + .share, not family or group.*). */
    blob wild_expect = tlv(4, d_def, sizeof(d_def));
    blob ext_tlv = tlv(4, d_ext, sizeof(d_ext));
    put(&wild_expect, ext_tlv.p, ext_tlv.n);
    bytes_equal(run(1, DICT(IG_KEY, S("agrp","MH9GU2HNKQ.com.burbn.*"), S("m_Limit","m_LimitAll"), B("r_Data")), 0),
                tlv(0x30, wild_expect.p, wild_expect.n));

    /* Update shared family group without altering default or extension items. */
    blob fam_q = DICT(IG_KEY, S("agrp","MH9GU2HNKQ.com.facebook.family"));
    blob fam_ch = DICT(BYTES(d_upd));
    call(2, &fam_q, &fam_ch, 0, 0);
    bytes_equal(run(1, DICT(IG_KEY, S("agrp","MH9GU2HNKQ.com.facebook.family"), B("r_Data")), 0),
                tlv(4, d_upd, sizeof(d_upd)));
    bytes_equal(run(1, DICT(IG_KEY, S("agrp","MH9GU2HNKQ.com.burbn.instagram"), B("r_Data")), 0),
                tlv(4, d_def, sizeof(d_def)));

    /* Updating agrp to collide with another existing group fails cleanly with -25299. */
    blob collide = DICT(S("agrp","MH9GU2HNKQ.com.burbn.instagram"));
    call(2, &fam_q, &collide, 0, -25299);
    bytes_equal(run(1, DICT(IG_KEY, S("agrp","MH9GU2HNKQ.com.facebook.family"), B("r_Data")), 0),
                tlv(4, d_upd, sizeof(d_upd)));

    /* Delete one shared group without disturbing the others. */
    run(3, DICT(IG_KEY, S("agrp","group.com.burbn.instagram")), 0);
    run(1, DICT(IG_KEY, S("agrp","group.com.burbn.instagram"), B("r_Data")), -25300);
    bytes_equal(run(1, DICT(IG_KEY, S("agrp","MH9GU2HNKQ.com.facebook.family"), B("r_Data")), 0),
                tlv(4, d_upd, sizeof(d_upd)));

    /* Strict container isolation: another app container B with the exact same
     * entitlements and shared agrp cannot see or alter container A's items. */
    assert(!container_set_home(home_b));
    run(1, DICT(IG_KEY, S("agrp","MH9GU2HNKQ.com.facebook.family"), B("r_Data")), -25300);
    run(1, DICT(IG_KEY, S("agrp","MH9GU2HNKQ.com.burbn.instagram"), B("r_Data")), -25300);
    run(0, DICT(IG_KEY, S("agrp","MH9GU2HNKQ.com.facebook.family"), BYTES(d_grp)), 0);
    bytes_equal(run(1, DICT(IG_KEY, S("agrp","MH9GU2HNKQ.com.facebook.family"), B("r_Data")), 0),
                tlv(4, d_grp, sizeof(d_grp)));
    run(3, DICT(IG_KEY), 0);
    char b_kc[1024];
    snprintf(b_kc, sizeof(b_kc), "%s/Library/Keychain/ioswine-keychain.bin", home_b);
    assert(!unlink(b_kc));
    snprintf(b_kc, sizeof(b_kc), "%s/Library/Keychain", home_b);
    assert(!rmdir(b_kc));
    snprintf(b_kc, sizeof(b_kc), "%s/Library", home_b);
    assert(!rmdir(b_kc));

    /* Switch back to container A: items intact; clean up. */
    assert(!container_set_home(home_a));
    bytes_equal(run(1, DICT(IG_KEY, S("agrp","MH9GU2HNKQ.com.facebook.family"), B("r_Data")), 0),
                tlv(4, d_upd, sizeof(d_upd)));
    run(3, DICT(IG_KEY), 0);
}

static __attribute__((noinline)) void instagram_fallbacks(void) {
    static const uint8_t d_def[] = {'i','g','1'}, d_grp[] = {'g','r','3'};
    /* Wildcard-only entitlement derives <TeamID>.<bundleID> default. */
    static const char wild_ent[] =
        "<plist version=\"1.0\"><dict>"
        "<key>keychain-access-groups</key><array><string>TEAM99.*</string></array>"
        "</dict></plist>";
    g_test_ent_xml = wild_ent;
    g_test_bundle_id = "com.burbn.instagram";
    bytes_equal(run(0, DICT(IG_KEY, BYTES(d_def), B("r_Attributes")), 0),
                DICT(IG_KEY, S("agrp","TEAM99.com.burbn.instagram")));
    run(3, DICT(IG_KEY), 0);

    /* Bundle-only fallback (no entitlements, e.g. re-signed Telegram IPA). */
    g_test_ent_xml = NULL;
    g_test_bundle_id = "ph.telegra.Telegraph";
    bytes_equal(run(0, DICT(IG_KEY, BYTES(d_def), B("r_Attributes")), 0),
                DICT(IG_KEY, S("agrp","ph.telegra.Telegraph")));
    run(0, DICT(IG_KEY, S("agrp","group.ph.telegra.Telegraph"), BYTES(d_grp)), 0);
    bytes_equal(run(1, DICT(IG_KEY, S("agrp","group.ph.telegra.Telegraph"), B("r_Data")), 0),
                tlv(4, d_grp, sizeof(d_grp)));
    run(3, DICT(IG_KEY), 0);

    g_test_ent_xml = NULL;
    g_test_bundle_id = NULL;
}

static __attribute__((noinline)) void instagram_shared_groups(const char *home_a, const char *home_b) {
    instagram_legacy_and_default(home_a);
    instagram_shared_crud();
    instagram_wildcard_update_and_isolation(home_a, home_b);
    instagram_fallbacks();
}
#undef IG_KEY

static void finish_child(pid_t child) {
    int status;
    assert(child > 0 && waitpid(child,&status,0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
}

static void concurrent_writers(void) {
    pid_t children[6];
    for (unsigned i=0; i<6; ++i) {
        children[i] = fork();
        if (!children[i]) {
            char account[24]; snprintf(account,sizeof(account),"concurrent-%u",i);
            run(0,DICT(S("class","genp"),S("acct",account),BYTES(original)),0);
            _exit(0);
        }
    }
    for (unsigned i=0; i<6; ++i) finish_child(children[i]);
    for (unsigned i=0; i<6; ++i) {
        char account[24]; snprintf(account,sizeof(account),"concurrent-%u",i);
        run(3,DICT(S("class","genp"),S("acct",account)),0);
    }
}

static void path(char *out, size_t cap, const char *parent, const char *rel) {
    int n = snprintf(out,cap,"%s/%s",parent,rel); assert(n > 0 && (size_t)n < cap);
}

int main(int argc, char **argv) {
    assert(!secitem_init() && !secitem_init());
    assert(!svchost_lookup_port("com.apple.securityd.general"));
    if (argc == 2) { assert(!container_set_home(argv[1])); expect_persisted(); return 0; }
    char tmp[] = "build/tests/host/secitem-XXXXXX", root[1024], a[1024], b[1024], library[1024], directory[1024], file[1024], temp[1024], other[1024];
    assert(mkdtemp(tmp) && realpath(tmp,root));
    path(a,sizeof(a),root,"A"); path(b,sizeof(b),root,"B");
    assert(!mkdir(a,0700) && !mkdir(b,0700));
    path(library,sizeof(library),a,"Library"); path(directory,sizeof(directory),library,"Keychain");
    path(file,sizeof(file),directory,"ioswine-keychain.bin"); path(temp,sizeof(temp),directory,"ioswine-keychain.tmp");
    blob q = DICT(PASSWORD), add = DICT(PASSWORD,BYTES(original)), data = DICT(PASSWORD,B("r_Data"));
    run(0,add,-25291); /* unconfigured home never uses cwd */
    assert(!container_set_home("/var/mobile")); run(0,add,-25291);
    assert(!container_set_home(a)); malformed(); metadata(); oauth(); instagram_shared_groups(a, b); concurrent_threads(); large_store();
    run(0,DICT(S("class","genp"),S("svce","default")),0);
    run(0,DICT(S("class","genp"),S("svce","default"),S("acct","")),-25299);
    run(3,DICT(S("class","genp"),S("svce","default"),S("acct","")),0);
    /* SpeedTest's KeychainManager: kSecAttrService as NSData. */
    {
        static const char svc[] = "com.ookla.speedtest";
        blob ookla = DICT(S("class","genp"),S("acct","deviceId"),D("svce",svc,sizeof(svc)-1),BYTES(original));
        run(1,DICT(S("class","genp"),S("acct","deviceId"),D("svce",svc,sizeof(svc)-1),S("m_Limit","m_LimitOne"),B("r_Data")),-25300);
        run(0,ookla,0);
        bytes_equal(run(1,DICT(S("class","genp"),S("acct","deviceId"),D("svce",svc,sizeof(svc)-1),B("r_Data")),0),
                    tlv(4,original,sizeof(original)));
        run(3,DICT(S("class","genp"),S("acct","deviceId"),D("svce",svc,sizeof(svc)-1)),0);
    }
    blob change = DICT(BYTES(changed));
    call(2,&q,&change,0,-25300);
    run(0,add,0); run(0,add,-25299);
    bytes_equal(run(1,data,0),tlv(4,original,sizeof(original)));
    bytes_equal(run(1,DICT(PASSWORD,S("sync","syna"),B("r_Data")),0),tlv(4,original,sizeof(original)));
    bytes_equal(run(1,DICT(PASSWORD,B("r_Attributes")),0),q);
    bytes_equal(run(1,DICT(PASSWORD,B("r_Attributes"),B("r_Data")),0),add);
    run(1,DICT(S("class","genp"),S("agrp","other")),-25300);
    struct stat s, old;
    assert(!stat(file,&old) && (old.st_mode & 0777) == 0600);
    int held = open(file,O_RDONLY); assert(held >= 0);
    assert(!mkdir(temp,0700)); /* force the temp-create path to fail */
    call(2,&q,&change,0,-36); assert(!rmdir(temp));
    bytes_equal(run(1,data,0),tlv(4,original,sizeof(original)));
    assert(!stat(file,&s) && s.st_ino == old.st_ino);
    assert(!symlink(file,temp)); /* stale temp name may never be followed */
    call(2,&q,&change,0,0);
    assert(!stat(file,&s) && s.st_ino != old.st_ino && (s.st_mode & 0777) == 0600 && access(temp,F_OK));
    assert(!fstat(held,&old) && old.st_nlink == 0); close(held);
    pid_t reader = fork();
    if (!reader) { execl(argv[0],argv[0],a,NULL); _exit(127); }
    finish_child(reader);
    assert(!container_set_home(b));
    path(other,sizeof(other),b,"Library"); assert(!symlink(library,other)); run(1,q,-25291); assert(!unlink(other));
    run(1,q,-25300); run(0,add,0); bytes_equal(run(1,data,0),tlv(4,original,sizeof(original)));
    run(3,q,0); run(1,q,-25300); run(3,q,-25300);
    path(other,sizeof(other),b,"Library/Keychain/ioswine-keychain.bin"); assert(!unlink(other));
    assert(!link(file,other)); run(1,q,-26275); assert(!unlink(other));
    assert(!symlink(file,other)); run(1,q,-36); assert(!unlink(other));
    assert(!container_set_home(a)); expect_persisted(); concurrent_writers();
    uint8_t big[1200] = {0};
    blob short_reply = DICT(S("class","genp"),S("acct","big"),BYTES(big),B("r_Data"));
    call_with_cap(0,&short_reply,NULL,0,-25301,1024); /* failed serialization must roll back */
    run(1,DICT(S("class","genp"),S("acct","big")),-25300);
    bytes_equal(run(0,short_reply,0),tlv(4,big,sizeof(big)));
    run(3,DICT(S("class","genp"),S("acct","big")),0);
    run(3,q,0); run(1,q,-25300); run(3,q,-25300);
    assert(!chmod(file,0644)); run(0,add,-26275); assert(!chmod(file,0600));
    run(0,add,0);
    int fd = open(file,O_RDWR); assert(fd >= 0 && !fstat(fd,&old));
    uint8_t byte; assert(pread(fd,&byte,1,old.st_size-1) == 1); byte ^= 1;
    assert(pwrite(fd,&byte,1,old.st_size-1) == 1);
    run(0,add,-26275); run(3,q,-26275);
    assert(!stat(file,&s) && s.st_ino == old.st_ino && s.st_size == old.st_size);
    assert(!ftruncate(fd,0)); close(fd); run(0,add,-26275);
    assert(!unlink(file) && !rmdir(directory) && !rmdir(library) && !rmdir(a));
    path(directory,sizeof(directory),b,"Library/Keychain"); path(library,sizeof(library),b,"Library");
    assert(!rmdir(directory) && !rmdir(library) && !rmdir(b) && !rmdir(root));
    puts("secitem_test: PASS wire/DER, CRUD, match limits, metadata, atomic rollback, restart, corruption, container isolation, concurrency, OAuth patterns, threads");
    return 0;
}
