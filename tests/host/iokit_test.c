/* iokit_test.c: host test for the IOKit + IOSurface emulation
 * (task 005, Part 3).
 *
 * A fake client issues the MIG messages IOSurface.framework would
 * send, against the emulation in-process: OSSerializeBinary
 * round-trips, the registry flow (matching, iterator, open), a
 * full surface lifecycle (create 1080x2400 BGRA, map, write,
 * lock/unlock, lookup from a second connection, use counts,
 * release), error shapes, and fuzz. Each scenario prints a PASS
 * line, and a TOTAL line at the end. The process returns nonzero
 * on any failed check.
 *
 * Build with the same private copy of src and host-shim/linux.h as
 * tools/host_tests.sh (standalone commands in the Metal discovery probe).
 * The 23G90 discovery tests also exercise real IPC send-right copyout and
 * deallocation; the older fixture cases call iokit_process_msg directly.
 *
 * WIRE NOTE: the request builder below follows the real 64-bit
 * Mach descriptor layout (xnu osfmk/mach/message.h,
 * mach_msg_ool_descriptor64_t; the in-tree ipc.h structs agree):
 * port descriptors are 12 bytes (name at slot+0, disposition at
 * slot+10, type 0 at slot+11) and OOL descriptors are 16 bytes
 * (address at slot+0, deallocate at slot+8, copy at slot+9, type
 * 1 at slot+11, size at slot+12). An earlier version of iokit.c
 * read the type at slot+15 and the port disposition at slot+14
 * and advanced 16 bytes per descriptor; the host test caught
 * that (a 40-byte OOL blob came back as size 0x01000028, and a
 * real port descriptor would push the body pointer 4 bytes
 * late). Both the implementation and this builder were fixed on
 * 2026-11-12 to the layout above; the reply parser reads reply
 * descriptors the same way (type at slot+11, port slots 12
 * bytes, OOL slots 16 bytes, OOL size at slot+12).
 *
 * No em dashes are used in this file.
 */
#define _GNU_SOURCE /* ppoll in the included ipc.c host implementation */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <sys/wait.h>
#include <assert.h>
#include <pthread.h>
#include "iokit.h"
#include "iosurface.h"
#include "ipc.c"

/* ------------------------------------------------------------------ */
/* Host stubs for the ipc_* / platform symbols the .c files need.     */
/* ------------------------------------------------------------------ */

/* lsk_getenv, as defined by init.c on the target. On the host this
 * stub reads the real environment, so IOSWINE_SVC_TRACE=1 works. */
const char *lsk_getenv(const char *name) {
    return getenv(name);
}

/* Unrelated kobjects must not receive the discovery RPCs. */
#define UNUSED_SERVICE(fn) int fn(const mach_msg_header_t *h, uint32_t n, uint8_t *b, \
        uint32_t cap, uint32_t *size) { (void)h; (void)n; (void)b; (void)cap; (void)size; abort(); }
UNUSED_SERVICE(launchd_process_msg)
UNUSED_SERVICE(bks_display_process_msg)
UNUSED_SERVICE(hidsys_process_msg)
UNUSED_SERVICE(svchost_process_msg)
UNUSED_SERVICE(notifyd_process_msg)
int hidsys_is_enabled(void) { return 0; }
void fakeboard_note_w00t(uint32_t s, uint32_t e) { (void)s; (void)e; abort(); }
int fakeboard_next_callout(uint8_t *b, uint32_t c, uint32_t *n, uint32_t *id) {
    (void)b; (void)c; (void)n; (void)id; return 0;
}
void snapshot_init(void) {}
void carender_init(void) {}
uint64_t mach_absolute_time(void) { static uint64_t ticks; return ++ticks; }
int mach_timebase_info(struct mach_timebase_info *p) { p->numer = p->denom = 1; return 0; }
int mach_vm_allocate(uint32_t task, uint64_t *addr, uint64_t n, int flags) {
    (void)task; (void)addr; (void)flags; assert(n == 0); return KERN_INVALID_ARGUMENT;
}
int mach_vm_deallocate(uint32_t task, uint64_t addr, uint64_t n) {
    (void)task; (void)addr; (void)n; abort();
}
static uint8_t property_output[2048];
static struct { uint32_t before, seed, after; } trap_output;
long lsk_copy_bytes(void *dst, const void *src, size_t n) {
    if (dst == &trap_output.seed) assert(g_ipc_lock.val == 1);
    if (!(dst == property_output && n <= sizeof(property_output)) &&
        !(dst == &trap_output.seed && n == sizeof(trap_output.seed))) return -1;
    memcpy(dst, src, n);
    return 0;
}

/* Anonymous shared mapping on the host; the target maps its memfd. */
int iosurface_host_alloc(uint64_t size, int *fd_out, void **ptr_out) {
    void *p;
    if (!fd_out || !ptr_out) return -1;
    if (size == 0 || size > 0x40000000ULL) return -1;
    p = sys_mmap(NULL, (size_t)size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if ((uintptr_t)p >= (uintptr_t)-4095) return -1;
    *fd_out = -1;
    *ptr_out = p;
    return 0;
}

void iosurface_host_free(int fd, void *ptr, uint64_t size) {
    (void)fd;
    assert(sys_munmap(ptr, (size_t)size) == 0);
}

static unsigned event_mappings;
static int fail_event_mapping;
int iosurface_host_event_map(uint64_t **writer, const uint64_t **reader) {
    if (fail_event_mapping) return -1;
    long fd = sys2(SYS_memfd_create, "iokit-test-event", 1);
    assert(fd >= 0 && !sys2(SYS_ftruncate, fd, 4096));
    *writer = sys_mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    *reader = sys_mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, 0);
    assert(!sys1(SYS_close, fd));
    assert((uintptr_t)*writer < (uintptr_t)-4095 && (uintptr_t)*reader < (uintptr_t)-4095);
    event_mappings += 2;
    return 0;
}
void iosurface_host_event_unmap(const void *p) {
    assert(event_mappings && !sys_munmap((void *)p, 4096));
    --event_mappings;
}

static pthread_mutex_t event_wait_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t event_wait_cond = PTHREAD_COND_INITIALIZER;
static int waiting_for_event;
long iosurface_host_event_futex(uint32_t *word, int op, uint32_t value, const void *timeout) {
    if (op == 137) {
        pthread_mutex_lock(&event_wait_mutex);
        waiting_for_event = 1;
        pthread_cond_signal(&event_wait_cond);
        pthread_mutex_unlock(&event_wait_mutex);
    }
    long rc = sys6(SYS_futex, word, op, value, timeout, 0, UINT32_MAX);
    return rc < 0 ? -errno : rc;
}

/* ------------------------------------------------------------------ */
/* Harness.                                                            */
/* ------------------------------------------------------------------ */

static int g_checks = 0;
static int g_failures = 0;

/* Per-scenario verdict: record the failure count at scenario
 * entry; the scenario passes when no new failure appeared. (A
 * global check would print FAIL for every later scenario after
 * the first failure anywhere.) */
static int g_scen_failures = 0;
#define SCEN_BEGIN() do { g_scen_failures = g_failures; } while (0)
#define SCEN_END() \
    printf("%s\n", g_failures == g_scen_failures ? "PASS" : "FAIL")

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        g_failures++; \
        printf("FAIL line %d: %s\n", __LINE__, #cond); \
    } \
} while (0)

#define CHECK_RC(rc) CHECK((rc) == 0)

/* Deterministic xorshift PRNG (same shape as the xpcwire test). */
static uint32_t g_rng = 0x12345678u;
static uint32_t rng_next(void) {
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 17;
    g_rng ^= g_rng << 5;
    return g_rng;
}

/* ------------------------------------------------------------------ */
/* Little-endian helpers and osser pool setup.                         */
/* ------------------------------------------------------------------ */

static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t rd64(const uint8_t *p) {
    return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32);
}

static void wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static void wr64(uint8_t *p, uint64_t v) {
    wr32(p, (uint32_t)(v & 0xffffffffu));
    wr32(p + 4, (uint32_t)(v >> 32));
}

static int streq(const char *a, const char *b) {
    return strcmp(a, b) == 0;
}

/* One osser pool, sized per the header's sizing rule. The pool
 * arrays must stay alive while a decoded tree is used. */
static osser_value g_pool_vals[128];
static osser_key g_pool_keys[128];
static osser_value *g_pool_objs[128];
static uint8_t g_pool_text[2048];

static void pool_reset(osser_pool *pool) {
    pool->vals = g_pool_vals;
    pool->vals_cap = 128;
    pool->vals_used = 0;
    pool->keys = g_pool_keys;
    pool->keys_cap = 128;
    pool->keys_used = 0;
    pool->objs = g_pool_objs;
    pool->objs_cap = 128;
    pool->objs_used = 0;
    pool->text = g_pool_text;
    pool->text_cap = 2048;
    pool->text_used = 0;
}

/* Decode a blob into the shared pool. Returns the decode result. */
static int pool_decode(const uint8_t *buf, uint32_t len,
                       osser_value **root_out) {
    osser_pool pool;
    pool_reset(&pool);
    return osser_decode(buf, len, &pool, root_out);
}

/* Decode with auto-detection into the shared pool. */
static int pool_decode_auto(const uint8_t *buf, uint32_t len,
                            osser_value **root_out) {
    osser_pool pool;
    pool_reset(&pool);
    return osser_decode_auto(buf, len, &pool, root_out);
}

/* Find a numeric dict entry and compare it to want. */
static int dict_num_eq(const osser_value *dict, const char *key,
                       uint64_t want) {
    const osser_value *v = NULL;
    uint64_t n = 0;
    if (osser_dict_find(dict, key, &v) != OSSER_ERR_OK) return 0;
    if (osser_as_uint64(v, &n) != OSSER_ERR_OK) return 0;
    return n == want;
}

/* Find a string dict entry and compare it to want. */
static int dict_str_eq(const osser_value *dict, const char *key,
                       const char *want) {
    const osser_value *v = NULL;
    const uint8_t *s = NULL;
    uint32_t len = 0;
    uint32_t i;
    if (osser_dict_find(dict, key, &v) != OSSER_ERR_OK) return 0;
    if (osser_as_string(v, &s, &len) != OSSER_ERR_OK) return 0;
    if (len != (uint32_t)strlen(want)) return 0;
    for (i = 0; i < len; i++) {
        if (s[i] != (uint8_t)want[i]) return 0;
    }
    return 1;
}

/* ------------------------------------------------------------------ */
/* MIG client: request builder and reply parser.                       */
/*                                                                     */
/* Request layout: 24-byte header, optional descriptor body
 * (u32 count, then port descriptors of 12 bytes and OOL
 * descriptors of 16 bytes; port descriptors carry the name at
 * slot+0, the disposition at slot+10 and the type (0) at
 * slot+11; OOL descriptors carry the address at slot+0, the
 * deallocate flag at slot+8, the copy flag at slot+9, the type
 * (1) at slot+11 and the size at slot+12), then the 8-byte NDR
 * record [0,0,0,0,1,0,0,0], then the routine fields.
 *
 * Reply layout: 24-byte header, optional descriptor body (u32
 * count, then 12-byte port slots and 16-byte OOL slots, type
 * byte at slot+11, OOL size at slot+12), then the NDR record,
 * then RetCode (u32), then the out parameters. Reply id =
 * request + 100.
 */
/* ------------------------------------------------------------------ */

#define TEST_REPLY_PORT 0x500u
#define TEST_TASK_PORT  0x777u

typedef struct {
    uint32_t kind; /* 0 = port descriptor, 1 = OOL descriptor */
    uint32_t name; /* port descriptor: port name */
    uint32_t disp; /* port descriptor: disposition */
    uint64_t addr; /* OOL descriptor: address */
    uint32_t size; /* OOL descriptor: byte size */
} mig_desc;

typedef struct {
    uint32_t id;         /* reply msgh_id */
    uint32_t retcode;    /* RetCode */
    uint32_t n_descs;
    uint32_t port_name[4]; /* port descriptor names, in order */
    uint64_t ool_addr[2];  /* OOL descriptor addresses, in order */
    uint32_t ool_size[2];  /* OOL descriptor sizes, in order */
    const uint8_t *payload; /* first byte after RetCode */
    uint32_t payload_len;
} mig_reply;

/* Build one MIG request. Returns the total size, or 0 when the
 * buffer is too small. */
static uint32_t build_mig_msg(uint8_t *buf, uint32_t cap,
                              mach_port_name_t dest, uint32_t id,
                              const mig_desc *descs, uint32_t ndescs,
                              const uint8_t *body, uint32_t body_len) {
    uint32_t total = 24u + 8u + body_len;
    uint32_t pos = 24;
    uint32_t i;
    if (ndescs > 0) {
        total += 4u; /* descriptor count */
        for (i = 0; i < ndescs; i++)
            total += (descs[i].kind == 0 ? 12u : 16u);
    }
    if (cap < total) return 0;
    wr32(buf + 0, ndescs > 0 ? 0x80001513u : 0x1513u);
    wr32(buf + 4, total);
    wr32(buf + 8, dest);
    wr32(buf + 12, TEST_REPLY_PORT);
    wr32(buf + 16, 0);
    wr32(buf + 20, id);
    if (ndescs > 0) {
        wr32(buf + pos, ndescs);
        pos += 4;
        for (i = 0; i < ndescs; i++) {
            uint8_t *d = buf + pos;
            if (descs[i].kind == 0) {
                memset(d, 0, 12);
                wr32(d + 0, descs[i].name);
                d[10] = (uint8_t)descs[i].disp;
                d[11] = 0; /* MACH_MSG_PORT_DESCRIPTOR */
                pos += 12;
            } else {
                memset(d, 0, 16);
                wr64(d + 0, descs[i].addr);
                d[8] = 0; /* deallocate */
                d[9] = 1; /* copy */
                d[11] = 1; /* MACH_MSG_OOL_DESCRIPTOR */
                wr32(d + 12, descs[i].size);
                pos += 16;
            }
        }
    }
    /* NDR record: int_rep 1, the rest 0. */
    memset(buf + pos, 0, 8);
    buf[pos + 4] = 1;
    pos += 8;
    if (body_len > 0) memcpy(buf + pos, body, body_len);
    return total;
}

/* Parse one MIG reply. Returns 0 on success, -1 on a malformed
 * reply. The payload and OOL addresses point into buf (for OOL
 * the address is a host pointer the test may dereference). */
static int parse_mig_reply(const uint8_t *buf, uint32_t size,
                           uint32_t req_id, mig_reply *out) {
    uint32_t ndr_off;
    uint32_t i;
    memset(out, 0, sizeof(*out));
    if (size < 36) return -1;
    out->id = rd32(buf + 20);
    if (out->id != req_id + 100) return -1;
    if (rd32(buf + 0) & 0x80000000u) {
        uint32_t off = 28;
        out->n_descs = rd32(buf + 24);
        if (out->n_descs > 4) return -1;
        for (i = 0; i < out->n_descs; i++) {
            const uint8_t *d;
            if (size < off + 12) return -1;
            d = buf + off;
            if (d[11] == 0) {
                out->port_name[i] = rd32(d + 0);
                off += 12;
            } else if (d[11] == 1) {
                /* OOL slots are counted separately; record them
                 * in the first free OOL slot. */
                uint32_t j = 0;
                if (size < off + 16) return -1;
                while (j < 2 && out->ool_size[j] != 0) j++;
                if (j >= 2) return -1;
                out->ool_addr[j] = rd64(d + 0);
                out->ool_size[j] = rd32(d + 12);
                off += 16;
            } else {
                return -1;
            }
        }
        ndr_off = off; /* first byte after the descriptors: NDR */
    } else {
        ndr_off = 24;
    }
    if (size < ndr_off + 12) return -1;
    out->retcode = rd32(buf + ndr_off + 8);
    out->payload = buf + ndr_off + 12;
    out->payload_len = size - (ndr_off + 12);
    return 0;
}

/* Deliver one built message to iokit_process_msg. The request
 * buffer and reply buffer are the caller's; the reply is parsed
 * into *rep_out when rep_out is not NULL. Returns the entry's
 * return value (0 or 1). */
static int mig_deliver(const uint8_t *msg, uint32_t msg_len,
                       uint8_t *reply_buf, uint32_t reply_cap,
                       uint32_t req_id, mig_reply *rep_out,
                       uint32_t *reply_size_out) {
    uint32_t reply_size = 0;
    int rc = iokit_process_msg((const mach_msg_header_t *)msg, msg_len,
                               reply_buf, reply_cap, &reply_size);
    if (reply_size_out) *reply_size_out = reply_size;
    if (rc != 1) return rc;
    if (reply_size == 0) return 1; /* one-way: no reply port */
    if (!rep_out) return 1;
    if (parse_mig_reply(reply_buf, reply_size, req_id, rep_out) != 0) {
        return -1;
    }
    return 1;
}

/* Build a counted-string body (u32 count including the NUL, then
 * the bytes, no padding: mig_cur_string does not skip padding). */
static uint32_t build_string_body(uint8_t *buf, uint32_t cap,
                                  const char *s) {
    uint32_t len = (uint32_t)strlen(s) + 1;
    if (cap < 4 + len) return 0;
    wr32(buf + 0, len);
    memcpy(buf + 4, s, len);
    return 4 + len;
}

/* One routine call with no descriptors and a raw body. Fills
 * *rep_out (when not NULL) and returns the deliver result. */
static int mig_call(mach_port_name_t dest, uint32_t id,
                    const uint8_t *body, uint32_t body_len,
                    mig_reply *rep_out, uint32_t *reply_size_out) {
    uint8_t msg[IOKIT_MAX_MIG_MSG];
    static uint8_t reply[IOKIT_MAX_REPLY];
    uint32_t msg_len = build_mig_msg(msg, sizeof(msg), dest, id,
                                     NULL, 0, body, body_len);
    if (msg_len == 0) return -1;
    return mig_deliver(msg, msg_len, reply, sizeof(reply), id,
                       rep_out, reply_size_out);
}

/* One routine call with descriptors. */
static int mig_call_descs(mach_port_name_t dest, uint32_t id,
                          const mig_desc *descs, uint32_t ndescs,
                          const uint8_t *body, uint32_t body_len,
                          mig_reply *rep_out, uint32_t *reply_size_out) {
    uint8_t msg[IOKIT_MAX_MIG_MSG];
    static uint8_t reply[IOKIT_MAX_REPLY];
    uint32_t msg_len = build_mig_msg(msg, sizeof(msg), dest, id,
                                     descs, ndescs, body, body_len);
    if (msg_len == 0) return -1;
    return mig_deliver(msg, msg_len, reply, sizeof(reply), id,
                       rep_out, reply_size_out);
}

/* Read a u32 out of a reply payload at offset off. */
static int rep_u32(const mig_reply *rep, uint32_t off, uint32_t *out) {
    if (off + 4 > rep->payload_len) return -1;
    *out = rd32(rep->payload + off);
    return 0;
}

/* Read a u64 out of a reply payload at offset off. */
static int rep_u64(const mig_reply *rep, uint32_t off, uint64_t *out) {
    if (off + 8 > rep->payload_len) return -1;
    *out = rd64(rep->payload + off);
    return 0;
}

/* ------------------------------------------------------------------ */
/* io_connect_method (2865) client.                                    */
/*                                                                     */
/* Request body: selector u32, scalar_in_cnt u32, scalars (u64       */
/* each), struct_in_len u32, struct bytes padded to 4, ool_in u64,   */
/* ool_in_size u64, inband_outputCnt u32, scalar_outputCnt u32,     */
/* ool_output u64, ool_output_size u64. Reply payload: RetCode,     */
/* inband_outputCnt u32, inband bytes (NOT padded),                  */
/* scalar_outputCnt u32, scalars (u64 each), ool_output_size u64.   */
/* ------------------------------------------------------------------ */

typedef struct {
    uint32_t retcode;
    const uint8_t *inband;
    uint32_t inband_len;
    uint64_t scalars[IOKIT_MAX_SCALARS];
    uint32_t scalar_cnt;
    uint64_t ool_size;
} method_result;

static uint32_t build_method_body(uint8_t *buf, uint32_t cap,
                                  uint32_t selector,
                                  const uint64_t *scalars,
                                  uint32_t nscalars,
                                  const uint8_t *struct_in,
                                  uint32_t struct_len,
                                  uint32_t struct_out_cap,
                                  uint32_t scalar_out_cap) {
    uint32_t pos = 0;
    uint32_t pad;
    uint32_t i;
    uint32_t need = 8u + 8u * nscalars + 4u + struct_len +
                    ((4u - (struct_len & 3u)) & 3u) + 16u + 16u;
    if (cap < need) return 0;
    wr32(buf + pos, selector);
    pos += 4;
    wr32(buf + pos, nscalars);
    pos += 4;
    for (i = 0; i < nscalars; i++) {
        wr64(buf + pos, scalars[i]);
        pos += 8;
    }
    wr32(buf + pos, struct_len);
    pos += 4;
    if (struct_len > 0) {
        memcpy(buf + pos, struct_in, struct_len);
        pos += struct_len;
    }
    pad = (4u - (struct_len & 3u)) & 3u;
    memset(buf + pos, 0, pad);
    pos += pad;
    wr64(buf + pos, 0); /* ool_in */
    pos += 8;
    wr64(buf + pos, 0); /* ool_in_size */
    pos += 8;
    wr32(buf + pos, struct_out_cap); /* inband_outputCnt */
    pos += 4;
    wr32(buf + pos, scalar_out_cap); /* scalar_outputCnt */
    pos += 4;
    wr64(buf + pos, 0); /* ool_output */
    pos += 8;
    wr64(buf + pos, 0); /* ool_output_size */
    pos += 8;
    return pos;
}

/* Call io_connect_method on conn and parse the reply into res.
 * Returns the deliver result (1 on a parsed reply, -1 on a
 * malformed reply, 0 when no reply could be built). */
/* A method reply is RetCode plus the output fields. A handler
 * that returns early (unknown connection, bad destination) builds
 * a bare reply with NO output fields at all: an empty payload is
 * a valid method reply, not a malformed one. */
static int call_method(mach_port_name_t conn, uint32_t selector,
                       const uint64_t *scalars, uint32_t nscalars,
                       const uint8_t *struct_in, uint32_t struct_len,
                       uint32_t struct_out_cap, uint32_t scalar_out_cap,
                       method_result *res) {
    uint8_t body[IOKIT_MAX_MIG_MSG];
    uint32_t body_len;
    mig_reply rep;
    uint32_t pos = 0;
    uint32_t i;
    int rc;
    memset(res, 0, sizeof(*res));
    body_len = build_method_body(body, sizeof(body), selector,
                                 scalars, nscalars, struct_in,
                                 struct_len, struct_out_cap,
                                 scalar_out_cap);
    if (body_len == 0) return -1;
    rc = mig_call(conn, IOKIT_MIG_CONNECT_METHOD, body, body_len,
                  &rep, NULL);
    if (rc != 1) return rc;
    res->retcode = rep.retcode;
    if (rep.payload_len == 0) return 1; /* bare error reply */
    if (rep.payload_len < 4) return -1;
    res->inband_len = rd32(rep.payload + pos);
    pos += 4;
    if (pos + res->inband_len > rep.payload_len) return -1;
    res->inband = rep.payload + pos;
    pos += res->inband_len;
    if (pos + 4 > rep.payload_len) return -1;
    res->scalar_cnt = rd32(rep.payload + pos);
    pos += 4;
    if (res->scalar_cnt > IOKIT_MAX_SCALARS) return -1;
    if (pos + 8u * res->scalar_cnt > rep.payload_len) return -1;
    for (i = 0; i < res->scalar_cnt; i++) {
        res->scalars[i] = rd64(rep.payload + pos);
        pos += 8;
    }
    if (pos + 8 > rep.payload_len) return -1;
    res->ool_size = rd64(rep.payload + pos);
    return 1;
}

/* ------------------------------------------------------------------ */
/* Scenario 1: OSSerializeBinary round-trip, worked vector, XML,     */
/* malformed blobs.                                                    */
/* ------------------------------------------------------------------ */

/* Part 1 section 2.3 worked example: {"AAAA": 0x193, "BBBB": 0x193}.
 * 44 bytes, little-endian. Note the EndCollection bit on the
 * dictionary tag and on the first value's tag. */
static const uint8_t g_worked_vec[] = {
    0xD3, 0x00, 0x00, 0x00,
    0x02, 0x00, 0x00, 0x81,
    0x04, 0x00, 0x00, 0x09,
    0x41, 0x41, 0x41, 0x41,
    0x20, 0x00, 0x00, 0x84,
    0x93, 0x01, 0x00, 0x00,
    0x04, 0x00, 0x00, 0x09,
    0x42, 0x42, 0x42, 0x42,
    0x20, 0x00, 0x00, 0x04,
    0x93, 0x01, 0x00, 0x00
};

/* The 1080x2400 BGRA create properties as an XML plist, the form
 * IOSurface.framework sends (Part 1 section 2.4). PixelFormat
 * 1095911234 is 0x41524742 ("BGRA"). AllocSize 10368000 is
 * 2400 * 4320, the pre-alignment row size; the emulation grows it
 * to cover the 64-byte aligned stride (see scenario 3). */
static const char g_create_xml[] =
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
    "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
    "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
    "<plist version=\"1.0\">\n"
    "<dict>\n"
    "<key>Width</key><integer>1080</integer>\n"
    "<key>Height</key><integer>2400</integer>\n"
    "<key>BytesPerRow</key><integer>4320</integer>\n"
    "<key>BytesPerElement</key><integer>4</integer>\n"
    "<key>PixelFormat</key><integer>1095911234</integer>\n"
    "<key>AllocSize</key><integer>10368000</integer>\n"
    "<key>CacheMode</key><integer>0</integer>\n"
    "<key>IOSurfaceClass</key><string>IOSurface</string>\n"
    "</dict>\n"
    "</plist>\n";

static void scen_1_osser(void) {
    osser_value *root = NULL;
    uint8_t blob[1024];
    osser_writer w;
    int rc;
    printf("SCENARIO 1: OSSerializeBinary round-trip + XML ... ");
    SCEN_BEGIN();
    /* Worked vector: decode and check every value. */
    rc = pool_decode(g_worked_vec, sizeof(g_worked_vec), &root);
    CHECK(rc == OSSER_ERR_OK);
    if (rc == OSSER_ERR_OK && root) {
        CHECK(root->type == OSSER_DICT);
        CHECK(root->count == 2);
        CHECK(dict_num_eq(root, "AAAA", 0x193));
        CHECK(dict_num_eq(root, "BBBB", 0x193));
    }
    /* Writer round-trip: every scalar and container type. */
    rc = osser_w_init(&w, blob, sizeof(blob));
    CHECK(rc == OSSER_ERR_OK);
    CHECK(osser_w_begin_dict(&w, 7) == OSSER_ERR_OK);
    CHECK(osser_w_key(&w, "Name") == OSSER_ERR_OK);
    CHECK(osser_w_string(&w, "IOSurfaceRoot") == OSSER_ERR_OK);
    CHECK(osser_w_key(&w, "Count") == OSSER_ERR_OK);
    CHECK(osser_w_u32(&w, 1080) == OSSER_ERR_OK);
    CHECK(osser_w_key(&w, "Big") == OSSER_ERR_OK);
    CHECK(osser_w_u64(&w, 0x1122334455667788ULL) == OSSER_ERR_OK);
    CHECK(osser_w_key(&w, "Flag") == OSSER_ERR_OK);
    CHECK(osser_w_bool(&w, 1) == OSSER_ERR_OK);
    CHECK(osser_w_key(&w, "Nested") == OSSER_ERR_OK);
    CHECK(osser_w_begin_dict(&w, 1) == OSSER_ERR_OK);
    CHECK(osser_w_key(&w, "Inner") == OSSER_ERR_OK);
    CHECK(osser_w_u32(&w, 7) == OSSER_ERR_OK);
    CHECK(osser_w_end_dict(&w) == OSSER_ERR_OK);
    CHECK(osser_w_key(&w, "List") == OSSER_ERR_OK);
    CHECK(osser_w_begin_array(&w, 3) == OSSER_ERR_OK);
    CHECK(osser_w_u32(&w, 1) == OSSER_ERR_OK);
    CHECK(osser_w_u32(&w, 2) == OSSER_ERR_OK);
    CHECK(osser_w_string(&w, "x") == OSSER_ERR_OK);
    CHECK(osser_w_end_array(&w) == OSSER_ERR_OK);
    CHECK(osser_w_key(&w, "Blob") == OSSER_ERR_OK);
    {
        static const uint8_t data3[3] = {0x01, 0x02, 0x03};
        CHECK(osser_w_data(&w, data3, 3) == OSSER_ERR_OK);
    }
    CHECK(osser_w_end_dict(&w) == OSSER_ERR_OK);
    CHECK(osser_w_error(&w) == OSSER_ERR_OK);
    CHECK(osser_w_len(&w) > 4);
    CHECK(rd32(blob) == OSSER_SIGNATURE);
    rc = pool_decode(blob, osser_w_len(&w), &root);
    CHECK(rc == OSSER_ERR_OK);
    if (rc == OSSER_ERR_OK && root) {
        const osser_value *v = NULL;
        const uint8_t *s = NULL;
        uint32_t slen = 0;
        uint64_t n = 0;
        int b = 0;
        CHECK(root->type == OSSER_DICT);
        CHECK(root->count == 7);
        CHECK(dict_str_eq(root, "Name", "IOSurfaceRoot"));
        CHECK(dict_num_eq(root, "Count", 1080));
        CHECK(dict_num_eq(root, "Big", 0x1122334455667788ULL));
        CHECK(osser_dict_find(root, "Flag", &v) == OSSER_ERR_OK);
        if (v) {
            CHECK(osser_as_bool(v, &b) == OSSER_ERR_OK);
            CHECK(b == 1);
        }
        CHECK(osser_dict_find(root, "Nested", &v) == OSSER_ERR_OK);
        if (v) CHECK(dict_num_eq(v, "Inner", 7));
        CHECK(osser_dict_find(root, "List", &v) == OSSER_ERR_OK);
        if (v) {
            CHECK(v->type == OSSER_ARRAY);
            CHECK(v->count == 3);
            CHECK(osser_as_uint64(&v->items[0], &n) == OSSER_ERR_OK);
            CHECK(n == 1);
            CHECK(osser_as_uint64(&v->items[1], &n) == OSSER_ERR_OK);
            CHECK(n == 2);
            CHECK(osser_as_string(&v->items[2], &s, &slen) ==
                  OSSER_ERR_OK);
            CHECK(slen == 1 && s[0] == 'x');
        }
        CHECK(osser_dict_find(root, "Blob", &v) == OSSER_ERR_OK);
        if (v) {
            CHECK(v->type == OSSER_DATA);
            CHECK(v->len == 3);
            CHECK(v->bytes[0] == 0x01 && v->bytes[2] == 0x03);
        }
        /* A missing key is NOT_FOUND, and a typed getter on the
         * wrong type is BAD_TYPE. */
        CHECK(osser_dict_find(root, "Nope", &v) == OSSER_ERR_NOT_FOUND);
        CHECK(osser_dict_find(root, "Name", &v) == OSSER_ERR_OK);
        if (v) CHECK(osser_as_uint64(v, &n) == OSSER_ERR_BAD_TYPE);
        /* Negative numbers round-trip as bit patterns. */
        CHECK(osser_w_init(&w, blob, sizeof(blob)) == OSSER_ERR_OK);
        CHECK(osser_w_s64(&w, -42) == OSSER_ERR_OK);
        rc = pool_decode(blob, osser_w_len(&w), &root);
        CHECK(rc == OSSER_ERR_OK);
        if (rc == OSSER_ERR_OK && root) {
            int64_t sn = 0;
            CHECK(osser_as_int64(root, &sn) == OSSER_ERR_OK);
            CHECK(sn == -42);
        }
    }
    /* Writer error paths: the count is enforced at write time
     * (osser_w_value_ok fails once remaining hits 0), and
     * end_dict fails when entries are missing. */
    CHECK(osser_w_init(&w, blob, sizeof(blob)) == OSSER_ERR_OK);
    CHECK(osser_w_begin_dict(&w, 1) == OSSER_ERR_OK);
    CHECK(osser_w_key(&w, "A") == OSSER_ERR_OK);
    CHECK(osser_w_u32(&w, 1) == OSSER_ERR_OK);
    CHECK(osser_w_key(&w, "B") != OSSER_ERR_OK); /* count exceeded */
    CHECK(osser_w_init(&w, blob, sizeof(blob)) == OSSER_ERR_OK);
    CHECK(osser_w_begin_dict(&w, 2) == OSSER_ERR_OK);
    CHECK(osser_w_key(&w, "A") == OSSER_ERR_OK);
    CHECK(osser_w_u32(&w, 1) == OSSER_ERR_OK);
    CHECK(osser_w_end_dict(&w) != OSSER_ERR_OK); /* one entry short */
    CHECK(osser_w_init(&w, blob, 4) == OSSER_ERR_OK);
    CHECK(osser_w_begin_dict(&w, 1) != OSSER_ERR_OK);
    /* XML decode of the create plist, then binary re-encode. */
    {
        osser_pool pool;
        osser_value *xroot = NULL;
        uint8_t bin[1024];
        osser_writer w2;
        osser_value *broot = NULL;
        pool_reset(&pool);
        rc = osser_xml_decode((const uint8_t *)g_create_xml,
                              (uint32_t)strlen(g_create_xml), &pool,
                              &xroot);
        CHECK(rc == OSSER_ERR_OK);
        if (rc == OSSER_ERR_OK && xroot) {
            CHECK(xroot->type == OSSER_DICT);
            CHECK(dict_num_eq(xroot, "Width", 1080));
            CHECK(dict_num_eq(xroot, "Height", 2400));
            CHECK(dict_num_eq(xroot, "BytesPerRow", 4320));
            CHECK(dict_num_eq(xroot, "PixelFormat", 1095911234u));
            CHECK(dict_num_eq(xroot, "AllocSize", 10368000));
            CHECK(dict_str_eq(xroot, "IOSurfaceClass", "IOSurface"));
            CHECK(osser_w_init(&w2, bin, sizeof(bin)) == OSSER_ERR_OK);
            CHECK(osser_w_value(&w2, xroot) == OSSER_ERR_OK);
            CHECK(osser_w_len(&w2) > 4);
            rc = pool_decode(bin, osser_w_len(&w2), &broot);
            CHECK(rc == OSSER_ERR_OK);
            if (rc == OSSER_ERR_OK && broot) {
                CHECK(dict_num_eq(broot, "Width", 1080));
                CHECK(dict_num_eq(broot, "Height", 2400));
                CHECK(dict_num_eq(broot, "PixelFormat", 1095911234u));
            }
        }
        /* Auto-detect picks the binary path for a binary blob
         * and the XML path for a plist. */
        rc = pool_decode_auto(g_worked_vec, sizeof(g_worked_vec),
                              &root);
        CHECK(rc == OSSER_ERR_OK);
        if (rc == OSSER_ERR_OK && root) {
            CHECK(dict_num_eq(root, "AAAA", 0x193));
        }
        rc = pool_decode_auto((const uint8_t *)g_create_xml,
                              (uint32_t)strlen(g_create_xml), &root);
        CHECK(rc == OSSER_ERR_OK);
        if (rc == OSSER_ERR_OK && root) {
            CHECK(dict_num_eq(root, "Width", 1080));
        }
        /* A real decodes from XML but has no binary form. */
        {
            static const char real_xml[] =
                "<plist version=\"1.0\"><dict>"
                "<key>Scale</key><real>2.5</real>"
                "</dict></plist>";
            osser_value *rroot = NULL;
            double d = 0.0;
            pool_reset(&pool);
            rc = osser_xml_decode((const uint8_t *)real_xml,
                                  (uint32_t)strlen(real_xml), &pool,
                                  &rroot);
            CHECK(rc == OSSER_ERR_OK);
            if (rc == OSSER_ERR_OK && rroot) {
                const osser_value *rv = NULL;
                CHECK(osser_dict_find(rroot, "Scale", &rv) ==
                      OSSER_ERR_OK);
                if (rv) {
                    CHECK(osser_as_double(rv, &d) == OSSER_ERR_OK);
                    CHECK(d == 2.5);
                }
                CHECK(osser_w_init(&w2, bin, sizeof(bin)) ==
                      OSSER_ERR_OK);
                CHECK(osser_w_value(&w2, rroot) == OSSER_ERR_BAD_TYPE);
            }
        }
    }
    /* Malformed blobs fail cleanly, never crash. */
    {
        static const uint8_t bad_sig[4] = {0x00, 0x00, 0x00, 0x00};
        static const uint8_t bad_tag[8] = {
            0xD3, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x05
        };
        /* dict(1), key "A", object reference 99 (out of range). */
        static const uint8_t bad_ref[] = {
            0xD3, 0x00, 0x00, 0x00,
            0x01, 0x00, 0x00, 0x81,
            0x01, 0x00, 0x00, 0x08,
            0x41, 0x00, 0x00, 0x00,
            0x63, 0x00, 0x00, 0x8c
        };
        /* dict(1), key "A", number claiming 0x800 bits (the
         * CVE-2016-4655 shape): the reader rejects non-32/64
         * bit lengths instead of over-reading. */
        static const uint8_t big_num[] = {
            0xD3, 0x00, 0x00, 0x00,
            0x01, 0x00, 0x00, 0x81,
            0x01, 0x00, 0x00, 0x08,
            0x41, 0x00, 0x00, 0x00,
            0x00, 0x08, 0x00, 0x84,
            0x00, 0x00, 0x00, 0x00
        };
        static const char bad_xml[] =
            "<plist version=\"1.0\"><dict><key>X</key></dict></plist>";
        rc = pool_decode(bad_sig, sizeof(bad_sig), &root);
        CHECK(rc == OSSER_ERR_BAD_SIG);
        rc = pool_decode(g_worked_vec, 20, &root);
        CHECK(rc != OSSER_ERR_OK);
        rc = pool_decode(bad_tag, sizeof(bad_tag), &root);
        CHECK(rc == OSSER_ERR_BAD_TAG);
        rc = pool_decode(bad_ref, sizeof(bad_ref), &root);
        CHECK(rc == OSSER_ERR_BAD_REF);
        rc = pool_decode(big_num, sizeof(big_num), &root);
        CHECK(rc == OSSER_ERR_BAD_TAG);
        rc = pool_decode(NULL, 0, &root);
        CHECK(rc != OSSER_ERR_OK);
        {
            osser_pool pool;
            osser_value *xroot = NULL;
            pool_reset(&pool);
            rc = osser_xml_decode((const uint8_t *)bad_xml,
                                  (uint32_t)strlen(bad_xml), &pool,
                                  &xroot);
            CHECK(rc != OSSER_ERR_OK);
            rc = osser_xml_decode(NULL, 0, &pool, &xroot);
            CHECK(rc != OSSER_ERR_OK);
        }
    }
    SCEN_END();
}

/* ------------------------------------------------------------------ */
/* Scenario 2: MIG registry flow.                                      */
/* ------------------------------------------------------------------ */

static mach_port_name_t g_master = MACH_PORT_NULL;
static mach_port_name_t g_root_port = MACH_PORT_NULL;
static mach_port_name_t g_conn1 = MACH_PORT_NULL;
static mach_port_name_t g_conn2 = MACH_PORT_NULL;

/* The 2804 matching dict as an XML plist (the original routine
 * takes an io_string_t, max 512 bytes). */
static const char g_match_xml[] =
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
    "<plist version=\"1.0\">\n"
    "<dict>\n"
    "<key>IOProviderClass</key><string>IOSurfaceRoot</string>\n"
    "</dict>\n"
    "</plist>\n";

static const char g_match_empty_xml[] =
    "<plist version=\"1.0\"><dict></dict></plist>";

static const char g_match_none_xml[] =
    "<plist version=\"1.0\"><dict>"
    "<key>IOProviderClass</key><string>NoSuchClass</string>"
    "</dict></plist>";

/* Read a counted string out of a reply payload (mig_rep_string
 * form: u32 count incl NUL, bytes, NUL, pad to 4). */
static int rep_string(const mig_reply *rep, char *out, uint32_t cap) {
    uint32_t count = 0;
    uint32_t copy;
    if (rep_u32(rep, 0, &count) != 0) return -1;
    if (count == 0 || count > rep->payload_len - 4) return -1;
    copy = count;
    if (copy > cap - 1) copy = cap - 1;
    memcpy(out, rep->payload + 4, copy);
    out[copy] = '\0';
    return 0;
}

static void scen_2_mig_registry(void) {
    mig_reply rep;
    int rc;
    uint8_t body[1024];
    uint32_t body_len;
    printf("SCENARIO 2: MIG registry flow ... ");
    SCEN_BEGIN();
    rc = iosurface_init();
    CHECK(rc == KERN_SUCCESS);
    g_master = iokit_master_port();
    CHECK(g_master != MACH_PORT_NULL);
    g_root_port = iosurface_root_port();
    CHECK(g_root_port != MACH_PORT_NULL);
    CHECK(g_root_port != g_master);
    /* 2804 get_matching_services with the XML dict: one match. */
    body_len = build_string_body(body, sizeof(body), g_match_xml);
    CHECK(body_len > 0);
    rc = mig_call(g_master, IOKIT_MIG_SERVICE_GET_MATCHING_SERVICES,
                  body, body_len, &rep, NULL);
    CHECK(rc == 1);
    CHECK(rep.retcode == kIOReturnSuccess);
    CHECK(rep.n_descs == 1);
    {
        mach_port_name_t iter = rep.port_name[0];
        mach_port_name_t svc;
        CHECK(iter != MACH_PORT_NULL);
        /* 2800 get_class on the iterator: "IOIterator". */
        rc = mig_call(iter, IOKIT_MIG_OBJECT_GET_CLASS, NULL, 0,
                      &rep, NULL);
        CHECK(rc == 1);
        CHECK(rep.retcode == kIOReturnSuccess);
        {
            char cls[64];
            CHECK(rep_string(&rep, cls, sizeof(cls)) == 0);
            CHECK(streq(cls, "IOIterator"));
        }
        /* 2802 iterator_next: the IOSurfaceRoot service, then
         * NULL when exhausted. */
        rc = mig_call(iter, IOKIT_MIG_ITERATOR_NEXT, NULL, 0,
                      &rep, NULL);
        CHECK(rc == 1);
        CHECK(rep.retcode == kIOReturnSuccess);
        CHECK(rep.n_descs == 1);
        svc = rep.port_name[0];
        CHECK(svc == g_root_port);
        rc = mig_call(iter, IOKIT_MIG_ITERATOR_NEXT, NULL, 0,
                      &rep, NULL);
        CHECK(rc == 1);
        CHECK(rep.retcode == kIOReturnSuccess);
        CHECK(rep.port_name[0] == MACH_PORT_NULL);
        /* 2834 iterator_is_valid is now false; 2803 reset brings
         * the service back. */
        rc = mig_call(iter, IOKIT_MIG_ITERATOR_IS_VALID, NULL, 0,
                      &rep, NULL);
        CHECK(rc == 1);
        CHECK(rep.retcode == kIOReturnSuccess);
        {
            uint32_t valid = 99;
            CHECK(rep_u32(&rep, 0, &valid) == 0);
            CHECK(valid == 0);
        }
        rc = mig_call(iter, IOKIT_MIG_ITERATOR_RESET, NULL, 0,
                      &rep, NULL);
        CHECK(rc == 1);
        CHECK(rep.retcode == kIOReturnSuccess);
        rc = mig_call(iter, IOKIT_MIG_ITERATOR_NEXT, NULL, 0,
                      &rep, NULL);
        CHECK(rc == 1);
        CHECK(rep.port_name[0] == g_root_port);
    }
    /* 2800 get_class on the root service, and 2801 conforms_to. */
    rc = mig_call(g_root_port, IOKIT_MIG_OBJECT_GET_CLASS, NULL, 0,
                  &rep, NULL);
    CHECK(rc == 1);
    CHECK(rep.retcode == kIOReturnSuccess);
    {
        char cls[64];
        CHECK(rep_string(&rep, cls, sizeof(cls)) == 0);
        CHECK(streq(cls, "IOSurfaceRoot"));
    }
    body_len = build_string_body(body, sizeof(body), "IOSurfaceRoot");
    rc = mig_call(g_root_port, IOKIT_MIG_OBJECT_CONFORMS_TO, body,
                  body_len, &rep, NULL);
    CHECK(rc == 1);
    CHECK(rep.retcode == kIOReturnSuccess);
    {
        uint32_t yes = 99;
        CHECK(rep_u32(&rep, 0, &yes) == 0);
        CHECK(yes == 1);
    }
    body_len = build_string_body(body, sizeof(body), "IOService");
    rc = mig_call(g_root_port, IOKIT_MIG_OBJECT_CONFORMS_TO, body,
                  body_len, &rep, NULL);
    CHECK(rc == 1);
    {
        uint32_t yes = 99;
        CHECK(rep_u32(&rep, 0, &yes) == 0);
        CHECK(yes == 1);
    }
    body_len = build_string_body(body, sizeof(body), "Nope");
    rc = mig_call(g_root_port, IOKIT_MIG_OBJECT_CONFORMS_TO, body,
                  body_len, &rep, NULL);
    CHECK(rc == 1);
    {
        uint32_t yes = 99;
        CHECK(rep_u32(&rep, 0, &yes) == 0);
        CHECK(yes == 0);
    }
    /* 2862 open_extended on the root service: a connection, plus
     * a result word of 0 after the port descriptor. */
    {
        mig_desc desc;
        uint32_t type = 0;
        desc.kind = 0;
        desc.name = TEST_TASK_PORT;
        desc.disp = MACH_MSG_TYPE_COPY_SEND;
        desc.addr = 0;
        desc.size = 0;
        wr32(body, type);
        rc = mig_call_descs(g_root_port,
                            IOKIT_MIG_SERVICE_OPEN_EXTENDED, &desc, 1,
                            body, 4, &rep, NULL);
        CHECK(rc == 1);
        CHECK(rep.retcode == kIOReturnSuccess);
        CHECK(rep.n_descs == 1);
        g_conn1 = rep.port_name[0];
        CHECK(g_conn1 != MACH_PORT_NULL);
        {
            uint32_t result = 99;
            CHECK(rep_u32(&rep, 0, &result) == 0);
            CHECK(result == 0);
        }
        /* get_class on the connection answers the service class. */
        rc = mig_call(g_conn1, IOKIT_MIG_OBJECT_GET_CLASS, NULL, 0,
                      &rep, NULL);
        CHECK(rc == 1);
        {
            char cls[64];
            CHECK(rep_string(&rep, cls, sizeof(cls)) == 0);
            CHECK(streq(cls, "IOSurfaceRoot"));
        }
    }
    /* 2805 get_property "SurfaceCount": an OOL binary blob, read
     * in-process from the reply descriptor's address. */
    body_len = build_string_body(body, sizeof(body), "SurfaceCount");
    rc = mig_call(g_root_port, IOKIT_MIG_REGISTRY_GET_PROPERTY, body,
                  body_len, &rep, NULL);
    CHECK(rc == 1);
    CHECK(rep.retcode == kIOReturnSuccess);
    CHECK(rep.n_descs == 1);
    CHECK(rep.ool_size[0] > 0);
    {
        osser_value *root = NULL;
        rc = pool_decode((const uint8_t *)(uintptr_t)rep.ool_addr[0],
                         rep.ool_size[0], &root);
        CHECK(rc == OSSER_ERR_OK);
        if (rc == OSSER_ERR_OK && root) {
            uint64_t n = 99;
            CHECK(osser_as_uint64(root, &n) == OSSER_ERR_OK);
            CHECK(n == 0);
        }
    }
    /* 2811 get_properties: the whole property dict as an OOL blob. */
    rc = mig_call(g_root_port, IOKIT_MIG_REGISTRY_GET_PROPERTIES,
                  NULL, 0, &rep, NULL);
    CHECK(rc == 1);
    CHECK(rep.retcode == kIOReturnSuccess);
    CHECK(rep.n_descs == 1);
    {
        osser_value *root = NULL;
        rc = pool_decode((const uint8_t *)(uintptr_t)rep.ool_addr[0],
                         rep.ool_size[0], &root);
        CHECK(rc == OSSER_ERR_OK);
        if (rc == OSSER_ERR_OK && root) {
            CHECK(root->type == OSSER_DICT);
            CHECK(dict_num_eq(root, "SurfaceCount", 0));
        }
    }
    /* 2805 with an unknown key answers NotFound, not silence. */
    body_len = build_string_body(body, sizeof(body), "NoSuchKey");
    rc = mig_call(g_root_port, IOKIT_MIG_REGISTRY_GET_PROPERTY, body,
                  body_len, &rep, NULL);
    CHECK(rc == 1);
    CHECK(rep.retcode == kIOReturnNotFound);
    /* 2872 _bin matching services: the dict travels as an OOL
     * binary blob. This exercises the OOL request descriptor. */
    {
        uint8_t blob[256];
        osser_writer w;
        mig_desc desc;
        CHECK(osser_w_init(&w, blob, sizeof(blob)) == OSSER_ERR_OK);
        CHECK(osser_w_begin_dict(&w, 1) == OSSER_ERR_OK);
        CHECK(osser_w_key(&w, "IOProviderClass") == OSSER_ERR_OK);
        CHECK(osser_w_string(&w, "IOSurfaceRoot") == OSSER_ERR_OK);
        CHECK(osser_w_end_dict(&w) == OSSER_ERR_OK);
        desc.kind = 1;
        desc.name = 0;
        desc.disp = 0;
        desc.addr = (uint64_t)(uintptr_t)blob;
        desc.size = osser_w_len(&w);
        rc = mig_call_descs(g_master,
                            IOKIT_MIG_SERVICE_GET_MATCHING_SERVICES_BIN,
                            &desc, 1, NULL, 0, &rep, NULL);
        CHECK(rc == 1);
        CHECK(rep.retcode == kIOReturnSuccess);
        CHECK(rep.n_descs == 1);
        {
            mach_port_name_t iter = rep.port_name[0];
            CHECK(iter != MACH_PORT_NULL);
            rc = mig_call(iter, IOKIT_MIG_ITERATOR_NEXT, NULL, 0,
                          &rep, NULL);
            CHECK(rc == 1);
            CHECK(rep.port_name[0] == g_root_port);
        }
        /* 2871 singular _bin: the service port directly. */
        rc = mig_call_descs(g_master,
                            IOKIT_MIG_SERVICE_GET_MATCHING_SERVICE_BIN,
                            &desc, 1, NULL, 0, &rep, NULL);
        CHECK(rc == 1);
        CHECK(rep.retcode == kIOReturnSuccess);
        CHECK(rep.port_name[0] == g_root_port);
    }
    /* A non-matching class yields an empty iterator. */
    body_len = build_string_body(body, sizeof(body), g_match_none_xml);
    rc = mig_call(g_master, IOKIT_MIG_SERVICE_GET_MATCHING_SERVICES,
                  body, body_len, &rep, NULL);
    CHECK(rc == 1);
    CHECK(rep.retcode == kIOReturnSuccess);
    {
        mach_port_name_t iter = rep.port_name[0];
        CHECK(iter != MACH_PORT_NULL);
        rc = mig_call(iter, IOKIT_MIG_ITERATOR_NEXT, NULL, 0,
                      &rep, NULL);
        CHECK(rc == 1);
        CHECK(rep.port_name[0] == MACH_PORT_NULL);
    }
    /* An empty matching dict matches everything, in registry
     * order: IOResources first, then IOSurfaceRoot. */
    body_len = build_string_body(body, sizeof(body), g_match_empty_xml);
    rc = mig_call(g_master, IOKIT_MIG_SERVICE_GET_MATCHING_SERVICES,
                  body, body_len, &rep, NULL);
    CHECK(rc == 1);
    CHECK(rep.retcode == kIOReturnSuccess);
    {
        mach_port_name_t iter = rep.port_name[0];
        mach_port_name_t aks_port = MACH_PORT_NULL;
        CHECK(iter != MACH_PORT_NULL);
        rc = mig_call(iter, IOKIT_MIG_ITERATOR_NEXT, NULL, 0,
                      &rep, NULL);
        CHECK(rc == 1);
        CHECK(rep.port_name[0] == g_master);
        rc = mig_call(iter, IOKIT_MIG_ITERATOR_NEXT, NULL, 0,
                      &rep, NULL);
        CHECK(rc == 1);
        aks_port = rep.port_name[0];
        CHECK(aks_port != MACH_PORT_NULL && aks_port != g_master && aks_port != g_root_port);
        rc = mig_call(iter, IOKIT_MIG_ITERATOR_NEXT, NULL, 0,
                      &rep, NULL);
        CHECK(rc == 1);
        CHECK(rep.port_name[0] == g_root_port);
        rc = mig_call(iter, IOKIT_MIG_ITERATOR_NEXT, NULL, 0,
                      &rep, NULL);
        CHECK(rc == 1);
        CHECK(rep.port_name[0] == MACH_PORT_NULL);
        /* Verify AppleKeyStore selector 7 (kAppleKeyStoreGetLockState) reports unlocked-since-boot (0x4). */
        {
            mig_desc desc = {0};
            uint8_t open_body[8];
            mach_port_name_t aks_conn = MACH_PORT_NULL;
            uint64_t in_s[1] = {0};
            method_result aks_res;
            desc.kind = 0;
            desc.name = TEST_TASK_PORT;
            desc.disp = MACH_MSG_TYPE_COPY_SEND;
            wr32(open_body, 0);
            rc = mig_call_descs(aks_port, IOKIT_MIG_SERVICE_OPEN_EXTENDED,
                                &desc, 1, open_body, 4, &rep, NULL);
            CHECK(rc == 1 && rep.retcode == kIOReturnSuccess && rep.port_name[0] != MACH_PORT_NULL);
            aks_conn = rep.port_name[0];
            /* libaks opens the user client (selector 0) before any query. */
            rc = call_method(aks_conn, 0U, NULL, 0, NULL, 0, 0, 0, &aks_res);
            CHECK(rc == 1 && aks_res.retcode == kIOReturnSuccess && aks_res.scalar_cnt == 0);
            rc = call_method(aks_conn, 7U, in_s, 1, NULL, 0, 0, 1, &aks_res);
            CHECK(rc == 1 && aks_res.retcode == kIOReturnSuccess && aks_res.scalar_cnt == 1 && aks_res.scalars[0] == 0x4ULL);
            (void)mig_call(aks_conn, IOKIT_MIG_SERVICE_CLOSE, NULL, 0, &rep, NULL);
        }
    }
    SCEN_END();
}

/* ------------------------------------------------------------------ */
/* Scenario 3: surface create, map, write, lock/unlock, planes.       */
/*                                                                     */
/* Expected numbers for the 1080x2400 BGRA create: the dict sends    */
/* BytesPerRow 4320 and AllocSize 10368000 (2400 * 4320); the       */
/* emulation aligns the stride up to 64 bytes (4320 -> 4352) and    */
/* grows the allocation to cover it (2400 * 4352 = 10444800).        */
/* ------------------------------------------------------------------ */

static uint32_t g_sid = 0;
static uint64_t g_map_addr = 0;
static uint64_t g_map_size = 0;

static void scen_3_surface_create_map_lock(void) {
    method_result res;
    int rc;
    printf("SCENARIO 3: create 1080x2400 BGRA + map + lock ... ");
    SCEN_BEGIN();
    if (g_conn1 == MACH_PORT_NULL) {
        printf("SKIPPED (no connection)\n");
        return;
    }
    /* Selector 0, create: XML properties in, 3016-byte struct out. */
    rc = call_method(g_conn1, IOSURFACE_SEL_CREATE, NULL, 0,
                     (const uint8_t *)g_create_xml,
                     (uint32_t)strlen(g_create_xml),
                     IOSURFACE_CREATE_OUT_SIZE, 2, &res);
    CHECK(rc == 1);
    CHECK(res.retcode == kIOReturnSuccess);
    CHECK(res.scalar_cnt == 1);
    CHECK(res.inband_len == IOSURFACE_CREATE_OUT_SIZE);
    g_sid = (uint32_t)res.scalars[0];
    CHECK(g_sid != 0);
    if (res.retcode == kIOReturnSuccess && res.inband_len >= 16) {
        uint32_t id_at_0 = rd32(res.inband + 0);
        uint64_t alloc_at_8 = rd64(res.inband + 8);
        osser_value *root = NULL;
        CHECK(id_at_0 == g_sid);
        CHECK(alloc_at_8 == 10444800u);
        /* The properties blob starts at offset 16. Decode and
         * check it now: the decoded tree points into the reply
         * buffer, which the next call overwrites. */
        rc = pool_decode(res.inband + 16, res.inband_len - 16, &root);
        CHECK(rc == OSSER_ERR_OK);
        if (rc == OSSER_ERR_OK && root) {
            const osser_value *planes = NULL;
            CHECK(root->type == OSSER_DICT);
            CHECK(dict_num_eq(root, "Width", 1080));
            CHECK(dict_num_eq(root, "Height", 2400));
            CHECK(dict_num_eq(root, "BytesPerRow", 4352));
            CHECK(dict_num_eq(root, "BytesPerElement", 4));
            CHECK(dict_num_eq(root, "PixelFormat", 1095911234u));
            CHECK(dict_num_eq(root, "AllocSize", 10444800));
            CHECK(dict_num_eq(root, "CacheMode", 0));
            CHECK(dict_num_eq(root, "Offset", 0));
            CHECK(osser_dict_find(root, "PlaneInfo", &planes) ==
                  OSSER_ERR_OK);
            if (planes) {
                CHECK(planes->type == OSSER_ARRAY);
                CHECK(planes->count == 1);
                if (planes->count == 1) {
                    const osser_value *pl = &planes->items[0];
                    CHECK(dict_num_eq(pl, "PlaneWidth", 1080));
                    CHECK(dict_num_eq(pl, "PlaneHeight", 2400));
                    CHECK(dict_num_eq(pl, "PlaneBytesPerRow", 4352));
                    CHECK(dict_num_eq(pl, "PlaneOffset", 0));
                    CHECK(dict_num_eq(pl, "PlaneSize", 10444800));
                }
            }
        }
    }
    CHECK(iosurface_surface_count() == 1);
    {
        iosurface_surface s;
        CHECK(iosurface_get_surface(g_sid, &s) == KERN_SUCCESS);
        CHECK(s.width == 1080);
        CHECK(s.height == 2400);
        CHECK(s.bytes_per_row == 4352);
        CHECK(s.pixel_format == IOSURFACE_PIXEL_FORMAT_BGRA);
        CHECK(s.alloc_size == 10444800u);
        CHECK(s.plane_count == 1);
        CHECK(s.use_count == 1);
        CHECK(s.lock_count == 0);
        CHECK(s.seed == 0);
        CHECK(s.addr != NULL);
        CHECK(s.map_size == 10444800u);
        {
            int fd = 42;
            CHECK(iosurface_fd(g_sid, &fd) == KERN_SUCCESS);
            CHECK(fd == -1); /* host hook: no memfd here */
        }
    }
    /* 2805 SurfaceCount is now 1. */
    {
        uint8_t body[256];
        uint32_t body_len;
        mig_reply rep;
        body_len = build_string_body(body, sizeof(body), "SurfaceCount");
        rc = mig_call(g_root_port, IOKIT_MIG_REGISTRY_GET_PROPERTY,
                      body, body_len, &rep, NULL);
        CHECK(rc == 1);
        CHECK(rep.retcode == kIOReturnSuccess);
        {
            osser_value *root = NULL;
            rc = pool_decode(
                (const uint8_t *)(uintptr_t)rep.ool_addr[0],
                rep.ool_size[0], &root);
            CHECK(rc == OSSER_ERR_OK);
            if (rc == OSSER_ERR_OK && root) {
                uint64_t n = 99;
                CHECK(osser_as_uint64(root, &n) == OSSER_ERR_OK);
                CHECK(n == 1);
            }
        }
    }
    /* Selector 13, get_limits. */
    rc = call_method(g_conn1, IOSURFACE_SEL_GET_LIMITS, NULL, 0,
                     NULL, 0, 24, 0, &res);
    CHECK(rc == 1);
    CHECK(res.retcode == kIOReturnSuccess);
    CHECK(res.inband_len == 24);
    if (res.inband_len == 24) {
        CHECK(rd64(res.inband + 0) == IOSURFACE_LIMIT_MAX_WIDTH);
        CHECK(rd64(res.inband + 8) == IOSURFACE_LIMIT_MAX_HEIGHT);
        CHECK(rd64(res.inband + 16) ==
              IOSURFACE_LIMIT_MAX_BYTES_PER_ROW);
    }
    /* Larger scratch buffers used with the original ABI still get the
     * 24-byte reply. Only a 40-byte request selects the 23G90 layout. */
    rc = call_method(g_conn1, IOSURFACE_SEL_GET_LIMITS, NULL, 0,
                     NULL, 0, 128, 0, &res);
    CHECK(rc == 1 && res.retcode == kIOReturnSuccess && res.inband_len == 24);
    if (res.inband_len == 24) CHECK(rd64(res.inband) == IOSURFACE_LIMIT_MAX_WIDTH);
    /* 2863 map_memory_into_task, memory_type = surface id. */
    {
        uint8_t body[32];
        mig_reply rep;
        wr32(body + 0, g_sid);
        wr64(body + 4, 0); /* address hint */
        wr64(body + 12, 0); /* size hint */
        wr32(body + 20, 0); /* flags */
        rc = mig_call(g_conn1, IOKIT_MIG_CONNECT_MAP_MEMORY_INTO_TASK,
                      body, 24, &rep, NULL);
        CHECK(rc == 1);
        CHECK(rep.retcode == kIOReturnSuccess);
        {
            uint64_t addr = 0;
            uint64_t size = 0;
            CHECK(rep_u64(&rep, 0, &addr) == 0);
            CHECK(rep_u64(&rep, 8, &size) == 0);
            CHECK(addr != 0);
            CHECK(size == 10444800u);
            g_map_addr = addr;
            g_map_size = size;
        }
    }
    /* Write a known pattern through the mapping and read it back. */
    if (g_map_addr != 0 && g_map_size == 10444800u) {
        uint8_t *base = (uint8_t *)(uintptr_t)g_map_addr;
        uint32_t i;
        for (i = 0; i < 256; i++) base[i] = (uint8_t)(i & 0xffu);
        wr64(base + 4096, 0xA5A5A5A5A5A5A5A5ULL);
        wr64(base + (uint32_t)g_map_size - 8, 0x5A5A5A5A5A5A5A5AULL);
        for (i = 0; i < 256; i++) {
            if (base[i] != (uint8_t)(i & 0xffu)) break;
        }
        CHECK(i == 256);
        CHECK(rd64(base + 4096) == 0xA5A5A5A5A5A5A5A5ULL);
        CHECK(rd64(base + (uint32_t)g_map_size - 8) ==
              0x5A5A5A5A5A5A5A5AULL);
        /* The surface struct's addr is the same mapping. */
        {
            iosurface_surface s;
            CHECK(iosurface_get_surface(g_sid, &s) == KERN_SUCCESS);
            CHECK((uint64_t)(uintptr_t)s.addr == g_map_addr);
            CHECK(rd64((const uint8_t *)s.addr + 4096) ==
                  0xA5A5A5A5A5A5A5A5ULL);
        }
    } else {
        CHECK(0); /* mapping failed above */
    }
    /* Lock (36) returns seed 0; unlock (37) bumps it to 1. */
    {
        uint64_t in[2];
        in[0] = g_sid;
        in[1] = 0;
        rc = call_method(g_conn1, IOSURFACE_SEL_LOCK, in, 2, NULL, 0,
                         0, 2, &res);
        CHECK(rc == 1);
        CHECK(res.retcode == kIOReturnSuccess);
        CHECK(res.scalar_cnt == 1);
        CHECK(res.scalars[0] == 0);
        rc = call_method(g_conn1, IOSURFACE_SEL_GET_SEED, in, 1, NULL,
                         0, 0, 2, &res);
        CHECK(rc == 1);
        CHECK(res.scalars[0] == 0);
        rc = call_method(g_conn1, IOSURFACE_SEL_UNLOCK, in, 2, NULL, 0,
                         0, 2, &res);
        CHECK(rc == 1);
        CHECK(res.retcode == kIOReturnSuccess);
        CHECK(res.scalars[0] == 1);
        rc = call_method(g_conn1, IOSURFACE_SEL_GET_SEED, in, 1, NULL,
                         0, 0, 2, &res);
        CHECK(rc == 1);
        CHECK(res.scalars[0] == 1);
        /* A second lock/unlock pair moves the seed to 2. */
        rc = call_method(g_conn1, IOSURFACE_SEL_LOCK, in, 2, NULL, 0,
                         0, 2, &res);
        CHECK(rc == 1);
        CHECK(res.scalars[0] == 1);
        rc = call_method(g_conn1, IOSURFACE_SEL_UNLOCK, in, 2, NULL, 0,
                         0, 2, &res);
        CHECK(rc == 1);
        CHECK(res.scalars[0] == 2);
    }
    /* Selector 40, get_plane_info: one 20-byte record. */
    {
        uint64_t in[1];
        in[0] = g_sid;
        rc = call_method(g_conn1, IOSURFACE_SEL_GET_PLANE_INFO, in, 1,
                         NULL, 0, 64, 2, &res);
        CHECK(rc == 1);
        CHECK(res.retcode == kIOReturnSuccess);
        CHECK(res.scalar_cnt == 1);
        CHECK(res.scalars[0] == 1);
        CHECK(res.inband_len == 20);
        if (res.inband_len == 20) {
            CHECK(rd32(res.inband + 0) == 0); /* offset */
            CHECK(rd32(res.inband + 4) == 10444800u); /* size */
            CHECK(rd32(res.inband + 8) == 4352); /* bytesPerRow */
            CHECK(rd32(res.inband + 12) == 1080); /* width */
            CHECK(rd32(res.inband + 16) == 2400); /* height */
        }
    }
    SCEN_END();
}

/* ------------------------------------------------------------------ */
/* Scenario 4: values, use counts, second client, release.            */
/* ------------------------------------------------------------------ */

static void scen_4_values_use_release(void) {
    method_result res;
    int rc;
    printf("SCENARIO 4: values + use counts + 2nd client + release ... ");
    SCEN_BEGIN();
    if (g_conn1 == MACH_PORT_NULL || g_sid == 0) {
        printf("SKIPPED (no surface)\n");
        return;
    }
    /* Selector 9, set_value: 23G90 12-byte header ([u32 id, 8 uninit bytes])
     * followed by binary [value, key] returning a 4-byte u32 values seed, plus
     * the legacy 8-byte XML [key, value] fallback. */
    {
        uint8_t in[512];
        uint32_t pos = 0;
        /* Authentic 23G90 binary [u64 value=12345, string key="TestKey"] at +12
         * with non-zero garbage in pad bytes +4..+11. */
        wr32(in + 0, g_sid);
        memset(in + 4, 0xaa, 8);
        pos = 12;
        wr32(in + pos, 0xd3); pos += 4;
        wr32(in + pos, 0x82000002u); pos += 4; /* array[2], EndCollection */
        wr32(in + pos, 0x04000020u); pos += 4; /* IOCF 32-bit number (8-byte body) */
        wr64(in + pos, 12345u); pos += 8;
        wr32(in + pos, 0x89000007u); pos += 4; /* string "TestKey" (7 bytes) */
        memcpy(in + pos, "TestKey", 7);
        in[pos + 7] = 0;
        pos += 8;
        rc = call_method(g_conn1, IOSURFACE_SEL_SET_VALUE, NULL, 0,
                         in, pos, 4, 0, &res);
        CHECK(rc == 1);
        CHECK(res.retcode == kIOReturnSuccess);
        CHECK(res.inband_len == 4);
        if (res.inband_len == 4) CHECK(rd32(res.inband) == 3u);
    }
    {
        static const char set_xml[] =
            "<plist version=\"1.0\"><array>"
            "<string>LegacyKey</string><integer>54321</integer>"
            "</array></plist>";
        uint8_t in[512];
        uint32_t in_len = 0;
        wr64(in + 0, g_sid);
        memcpy(in + 8, set_xml, strlen(set_xml));
        in_len = 8u + (uint32_t)strlen(set_xml);
        rc = call_method(g_conn1, IOSURFACE_SEL_SET_VALUE, NULL, 0,
                         in, in_len, 0, 0, &res);
        CHECK(rc == 1);
        CHECK(res.retcode == kIOReturnSuccess);
    }
    /* Selector 10, get_value: id u64 at 0, NUL-terminated key at 8.
     * The reply is a u32 blob length plus a binary blob. */
    {
        uint8_t in[64];
        wr64(in + 0, g_sid);
        memcpy(in + 8, "TestKey", 8); /* includes the NUL */
        rc = call_method(g_conn1, IOSURFACE_SEL_GET_VALUE, NULL, 0,
                         in, 16, 512, 0, &res);
        CHECK(rc == 1);
        CHECK(res.retcode == kIOReturnSuccess);
        CHECK(res.inband_len >= 4);
        if (res.inband_len >= 4) {
            uint32_t blob_len = rd32(res.inband + 0);
            osser_value *root = NULL;
            CHECK(blob_len == res.inband_len - 4);
            rc = pool_decode(res.inband + 4, blob_len, &root);
            CHECK(rc == OSSER_ERR_OK);
            if (rc == OSSER_ERR_OK && root) {
                uint64_t n = 0;
                CHECK(osser_as_uint64(root, &n) == OSSER_ERR_OK);
                CHECK(n == 12345);
            }
        }
        /* Legacy 8-byte XML [key, value] fallback also stored LegacyKey. */
        memcpy(in + 8, "LegacyKey", 10); /* includes the NUL */
        rc = call_method(g_conn1, IOSURFACE_SEL_GET_VALUE, NULL, 0,
                         in, 18, 512, 0, &res);
        CHECK(rc == 1);
        CHECK(res.retcode == kIOReturnSuccess);
        if (res.inband_len >= 4) {
            uint32_t blob_len = rd32(res.inband + 0);
            osser_value *root = NULL;
            CHECK(blob_len == res.inband_len - 4);
            rc = pool_decode(res.inband + 4, blob_len, &root);
            CHECK(rc == OSSER_ERR_OK);
            if (rc == OSSER_ERR_OK && root) {
                uint64_t n = 0;
                CHECK(osser_as_uint64(root, &n) == OSSER_ERR_OK);
                CHECK(n == 54321);
            }
        }
        /* An unknown key answers NotFound. */
        memcpy(in + 8, "NoSuchKey", 10); /* includes the NUL */
        rc = call_method(g_conn1, IOSURFACE_SEL_GET_VALUE, NULL, 0,
                         in, 18, 512, 0, &res);
        CHECK(rc == 1);
        CHECK(res.retcode == kIOReturnNotFound);
    }
    /* Use counts: create started at 1. */
    {
        uint64_t in[1];
        in[0] = g_sid;
        rc = call_method(g_conn1, IOSURFACE_SEL_GET_USE_COUNT, in, 1,
                         NULL, 0, 0, 2, &res);
        CHECK(rc == 1);
        CHECK(res.scalars[0] == 1);
    }
    /* Selector 35, create_port: a fresh port, use count +1.
     * Selector 34, lookup_from_port, finds the same surface. */
    {
        uint64_t in[1];
        mach_port_name_t sport = MACH_PORT_NULL;
        in[0] = g_sid;
        rc = call_method(g_conn1, IOSURFACE_SEL_CREATE_PORT, in, 1,
                         NULL, 0, 0, 2, &res);
        CHECK(rc == 1);
        CHECK(res.retcode == kIOReturnSuccess);
        CHECK(res.scalar_cnt == 1);
        sport = (mach_port_name_t)res.scalars[0];
        CHECK(sport != MACH_PORT_NULL);
        rc = call_method(g_conn1, IOSURFACE_SEL_GET_USE_COUNT, in, 1,
                         NULL, 0, 0, 2, &res);
        CHECK(rc == 1);
        CHECK(res.scalars[0] == 2);
        in[0] = sport;
        rc = call_method(g_conn1, IOSURFACE_SEL_LOOKUP_FROM_PORT, in,
                         1, NULL, 0, 4096, 2, &res);
        CHECK(rc == 1);
        CHECK(res.retcode == kIOReturnSuccess);
        CHECK(res.scalar_cnt == 1);
        CHECK(res.scalars[0] == g_sid);
        if (res.retcode == kIOReturnSuccess) {
            osser_value *root = NULL;
            rc = pool_decode(res.inband, res.inband_len, &root);
            CHECK(rc == OSSER_ERR_OK);
            if (rc == OSSER_ERR_OK && root) {
                CHECK(dict_num_eq(root, "Width", 1080));
                CHECK(dict_num_eq(root, "Height", 2400));
            }
        }
        in[0] = 0x9999;
        rc = call_method(g_conn1, IOSURFACE_SEL_LOOKUP_FROM_PORT, in,
                         1, NULL, 0, 4096, 2, &res);
        CHECK(rc == 1);
        CHECK(res.retcode == kIOReturnNotFound);
    }
    /* A second connection (plain 2815 open this time) looks the
     * surface up by id (selector 38): the global id table makes
     * the id valid on any connection of the process. */
    {
        mig_desc desc;
        uint32_t type = 0;
        mig_reply rep;
        uint64_t in[1];
        desc.kind = 0;
        desc.name = TEST_TASK_PORT;
        desc.disp = MACH_MSG_TYPE_COPY_SEND;
        desc.addr = 0;
        desc.size = 0;
        {
            uint8_t body[4];
            wr32(body, type);
            rc = mig_call_descs(g_root_port, IOKIT_MIG_SERVICE_OPEN,
                                &desc, 1, body, 4, &rep, NULL);
        }
        CHECK(rc == 1);
        CHECK(rep.retcode == kIOReturnSuccess);
        g_conn2 = rep.port_name[0];
        CHECK(g_conn2 != MACH_PORT_NULL);
        CHECK(g_conn2 != g_conn1);
        in[0] = g_sid;
        rc = call_method(g_conn2, IOSURFACE_SEL_LOOKUP, in, 1, NULL,
                         0, 4096, 2, &res);
        CHECK(rc == 1);
        CHECK(res.retcode == kIOReturnSuccess);
        CHECK(res.scalar_cnt == 1);
        CHECK(res.scalars[0] == g_sid);
        if (res.retcode == kIOReturnSuccess) {
            osser_value *root = NULL;
            rc = pool_decode(res.inband, res.inband_len, &root);
            CHECK(rc == OSSER_ERR_OK);
            if (rc == OSSER_ERR_OK && root) {
                CHECK(dict_num_eq(root, "Width", 1080));
            }
        }
    }
    /* Purge (43) is a no-op success; set_notify (17) legacy scalar
     * form still succeeds, plus 23G90 async SetSurfaceNotify (17)
     * and sync RemoveSurfaceNotify (18) contracts + negative controls. */
    {
        uint64_t in[2];
        in[0] = g_sid;
        in[1] = 1;
        rc = call_method(g_conn1, IOSURFACE_SEL_PURGE, in, 1, NULL,
                         0, 0, 0, &res);
        CHECK(rc == 1);
        CHECK(res.retcode == kIOReturnSuccess);
        rc = call_method(g_conn1, IOSURFACE_SEL_SET_NOTIFY, in, 2,
                         NULL, 0, 0, 0, &res);
        CHECK(rc == 1);
        CHECK(res.retcode == kIOReturnSuccess);

        /* 23G90 IOSurfaceClientSetSurfaceNotify (selector 17, async):
         * wake_receive != 0, async_ref[3]={0, cb, refcon}, struct_in[24]={cb, refcon, 0}. */
        uint8_t nbuf[IOSURFACE_NOTIFY_STRUCT_SIZE_23G90];
        const uint64_t cb = 0x1b2297500ULL;
        const uint64_t refcon = 0x600001234560ULL;
        wr64(nbuf + 0, cb);
        wr64(nbuf + 8, refcon);
        wr64(nbuf + 16, 0ULL);

        iokit_method_call acall;
        memset(&acall, 0, sizeof(acall));
        acall.selector = IOSURFACE_SEL_SET_NOTIFY;
        acall.wake_receive = TEST_REPLY_PORT;
        acall.async_ref_count = 3;
        acall.async_ref[0] = 0;
        acall.async_ref[1] = cb;
        acall.async_ref[2] = refcon;
        acall.struct_in = nbuf;
        acall.struct_in_len = sizeof(nbuf);
        iosurface_connect_method(g_conn1, &acall);
        CHECK(acall.retcode == kIOReturnSuccess);

        /* Negative control: missing wake_receive with 24-byte struct. */
        acall.wake_receive = MACH_PORT_NULL;
        iosurface_connect_method(g_conn1, &acall);
        CHECK(acall.retcode == kIOReturnBadArgument);

        /* Negative control: wrong async_ref_count. */
        acall.wake_receive = TEST_REPLY_PORT;
        acall.async_ref_count = 2;
        iosurface_connect_method(g_conn1, &acall);
        CHECK(acall.retcode == kIOReturnBadArgument);

        /* Negative control: truncated struct_in. */
        acall.async_ref_count = 3;
        acall.struct_in_len = 16;
        iosurface_connect_method(g_conn1, &acall);
        CHECK(acall.retcode == kIOReturnBadArgument);

        /* Negative control: mismatched callback between struct_in and async_ref[1]. */
        acall.struct_in_len = sizeof(nbuf);
        wr64(nbuf + 0, cb + 4);
        iosurface_connect_method(g_conn1, &acall);
        CHECK(acall.retcode == kIOReturnBadArgument);

        /* Negative control: non-zero reserved u64 at +16. */
        wr64(nbuf + 0, cb);
        wr64(nbuf + 16, 1ULL);
        iosurface_connect_method(g_conn1, &acall);
        CHECK(acall.retcode == kIOReturnBadArgument);

        /* 23G90 IOSurfaceClientRemoveSurfaceNotify (selector 18, sync MIG 2865):
         * struct_in[24]={0, refcon, 0}. */
        wr64(nbuf + 0, 0ULL);
        wr64(nbuf + 8, refcon);
        wr64(nbuf + 16, 0ULL);
        rc = call_method(g_conn1, IOSURFACE_SEL_REMOVE_NOTIFY, NULL, 0,
                         nbuf, sizeof(nbuf), 0, 0, &res);
        CHECK(rc == 1);
        CHECK(res.retcode == kIOReturnSuccess);

        /* Negative controls for selector 18: short struct, non-zero reserved, unexpected scalar. */
        rc = call_method(g_conn1, IOSURFACE_SEL_REMOVE_NOTIFY, NULL, 0,
                         nbuf, 16, 0, 0, &res);
        CHECK(rc == 1);
        CHECK(res.retcode == kIOReturnBadArgument);
        wr64(nbuf + 0, 1ULL);
        rc = call_method(g_conn1, IOSURFACE_SEL_REMOVE_NOTIFY, NULL, 0,
                         nbuf, sizeof(nbuf), 0, 0, &res);
        CHECK(rc == 1);
        CHECK(res.retcode == kIOReturnBadArgument);
        wr64(nbuf + 0, 0ULL);
        rc = call_method(g_conn1, IOSURFACE_SEL_REMOVE_NOTIFY, in, 1,
                         nbuf, sizeof(nbuf), 0, 0, &res);
        CHECK(rc == 1);
        CHECK(res.retcode == kIOReturnBadArgument);
    }
    /* Release once: use count 2 -> 1, surface alive. Lock it,
     * release while locked: Busy, count unchanged. Unlock, then
     * release again: count 1 -> 0, surface destroyed. */
    {
        uint64_t in[2];
        in[0] = g_sid;
        in[1] = 0;
        rc = call_method(g_conn1, IOSURFACE_SEL_RELEASE, in, 1, NULL,
                         0, 0, 0, &res);
        CHECK(rc == 1);
        CHECK(res.retcode == kIOReturnSuccess);
        rc = call_method(g_conn1, IOSURFACE_SEL_GET_USE_COUNT, in, 1,
                         NULL, 0, 0, 2, &res);
        CHECK(rc == 1);
        CHECK(res.scalars[0] == 1);
        rc = call_method(g_conn1, IOSURFACE_SEL_LOCK, in, 2, NULL, 0,
                         0, 2, &res);
        CHECK(rc == 1);
        CHECK(res.retcode == kIOReturnSuccess);
        rc = call_method(g_conn1, IOSURFACE_SEL_RELEASE, in, 1, NULL,
                         0, 0, 0, &res);
        CHECK(rc == 1);
        CHECK(res.retcode == kIOReturnBusy);
        rc = call_method(g_conn1, IOSURFACE_SEL_GET_USE_COUNT, in, 1,
                         NULL, 0, 0, 2, &res);
        CHECK(rc == 1);
        CHECK(res.scalars[0] == 1);
        rc = call_method(g_conn1, IOSURFACE_SEL_UNLOCK, in, 2, NULL,
                         0, 0, 2, &res);
        CHECK(rc == 1);
        CHECK(res.scalars[0] == 3);
        rc = call_method(g_conn1, IOSURFACE_SEL_RELEASE, in, 1, NULL,
                         0, 0, 0, &res);
        CHECK(rc == 1);
        CHECK(res.retcode == kIOReturnSuccess);
        CHECK(iosurface_surface_count() == 0);
        /* A later lookup fails, and so do use count and map. */
        rc = call_method(g_conn1, IOSURFACE_SEL_LOOKUP, in, 1, NULL,
                         0, 4096, 2, &res);
        CHECK(rc == 1);
        CHECK(res.retcode == kIOReturnNotFound);
        rc = call_method(g_conn1, IOSURFACE_SEL_GET_USE_COUNT, in, 1,
                         NULL, 0, 0, 2, &res);
        CHECK(rc == 1);
        CHECK(res.retcode == kIOReturnNotFound);
        {
            uint8_t body[32];
            mig_reply rep;
            wr32(body + 0, g_sid);
            wr64(body + 4, 0);
            wr64(body + 12, 0);
            wr32(body + 20, 0);
            rc = mig_call(g_conn1,
                          IOKIT_MIG_CONNECT_MAP_MEMORY_INTO_TASK,
                          body, 24, &rep, NULL);
            CHECK(rc == 1);
            CHECK(rep.retcode == kIOReturnBadArgument);
        }
        /* Releasing a destroyed surface is NotFound, not a crash. */
        rc = call_method(g_conn1, IOSURFACE_SEL_RELEASE, in, 1, NULL,
                         0, 0, 0, &res);
        CHECK(rc == 1);
        CHECK(res.retcode == kIOReturnNotFound);
    }
    /* SurfaceCount is back to 0. */
    {
        uint8_t body[256];
        uint32_t body_len;
        mig_reply rep;
        body_len = build_string_body(body, sizeof(body), "SurfaceCount");
        rc = mig_call(g_root_port, IOKIT_MIG_REGISTRY_GET_PROPERTY,
                      body, body_len, &rep, NULL);
        CHECK(rc == 1);
        CHECK(rep.retcode == kIOReturnSuccess);
        {
            osser_value *root = NULL;
            rc = pool_decode(
                (const uint8_t *)(uintptr_t)rep.ool_addr[0],
                rep.ool_size[0], &root);
            CHECK(rc == OSSER_ERR_OK);
            if (rc == OSSER_ERR_OK && root) {
                uint64_t n = 99;
                CHECK(osser_as_uint64(root, &n) == OSSER_ERR_OK);
                CHECK(n == 0);
            }
        }
    }
    SCEN_END();
}

/* ------------------------------------------------------------------ */
/* Scenario 5: error shapes. Never silence, never a crash.            */
/* ------------------------------------------------------------------ */

static void scen_5_errors(void) {
    mig_reply rep;
    method_result res;
    int rc;
    printf("SCENARIO 5: error shapes ... ");
    SCEN_BEGIN();
    /* Unknown MIG routine id: an error reply, never silence. */
    rc = mig_call(g_master, 2999, NULL, 0, &rep, NULL);
    CHECK(rc == 1);
    CHECK(rep.retcode == KERN_INVALID_ARGUMENT);
    CHECK(rep.id == 2999 + 100);
    rc = mig_call(0x9999, 2999, NULL, 0, &rep, NULL);
    CHECK(rc == 1);
    CHECK(rep.retcode == KERN_INVALID_ARGUMENT);
    /* Unknown selector on a live connection: Unsupported. */
    if (g_conn1 != MACH_PORT_NULL) {
        rc = call_method(g_conn1, 99, NULL, 0, NULL, 0, 0, 0, &res);
        CHECK(rc == 1);
        CHECK(res.retcode == kIOReturnUnsupported);
        /* A method on a bogus connection port: InvalidArgument. */
        rc = call_method(0x9999, IOSURFACE_SEL_GET_SEED, NULL, 0,
                         NULL, 0, 0, 0, &res);
        CHECK(rc == 1);
        CHECK(res.retcode == KERN_INVALID_ARGUMENT);
        /* A method with too few scalars: BadArgument. */
        rc = call_method(g_conn1, IOSURFACE_SEL_GET_SEED, NULL, 0,
                         NULL, 0, 0, 2, &res);
        CHECK(rc == 1);
        CHECK(res.retcode == kIOReturnBadArgument);
        /* A method for an unknown surface id: NotFound. */
        {
            uint64_t in[1];
            in[0] = 0xFFFFFFu;
            rc = call_method(g_conn1, IOSURFACE_SEL_LOOKUP, in, 1,
                             NULL, 0, 4096, 2, &res);
            CHECK(rc == 1);
            CHECK(res.retcode == kIOReturnNotFound);
            rc = call_method(g_conn1, IOSURFACE_SEL_GET_SEED, in, 1,
                             NULL, 0, 0, 2, &res);
            CHECK(rc == 1);
            CHECK(res.retcode == kIOReturnNotFound);
        }
    }
    /* A header-only message (no NDR record): the parse fails and
     * an error reply is still built. */
    {
        uint8_t msg[24];
        static uint8_t reply[IOKIT_MAX_REPLY];
        uint32_t reply_size = 0;
        wr32(msg + 0, 0x1513u);
        wr32(msg + 4, 24);
        wr32(msg + 8, g_master);
        wr32(msg + 12, TEST_REPLY_PORT);
        wr32(msg + 16, 0);
        wr32(msg + 20, IOKIT_MIG_OBJECT_GET_CLASS);
        rc = iokit_process_msg((const mach_msg_header_t *)msg, 24,
                               reply, sizeof(reply), &reply_size);
        CHECK(rc == 1);
        CHECK(reply_size >= 36);
        CHECK(parse_mig_reply(reply, reply_size,
                              IOKIT_MIG_OBJECT_GET_CLASS, &rep) == 0);
        CHECK(rep.retcode == KERN_INVALID_ARGUMENT);
    }
    /* A message shorter than the header: no reply can be built. */
    {
        uint8_t msg[16];
        static uint8_t reply[IOKIT_MAX_REPLY];
        uint32_t reply_size = 99;
        memset(msg, 0, sizeof(msg));
        rc = iokit_process_msg((const mach_msg_header_t *)msg, 16,
                               reply, sizeof(reply), &reply_size);
        CHECK(rc == 0);
    }
    /* Bad create inputs: missing Width, zero Width, non-plist. */
    if (g_conn1 != MACH_PORT_NULL) {
        static const char no_width[] =
            "<plist version=\"1.0\"><dict>"
            "<key>Height</key><integer>2400</integer>"
            "</dict></plist>";
        static const char zero_width[] =
            "<plist version=\"1.0\"><dict>"
            "<key>Width</key><integer>0</integer>"
            "<key>Height</key><integer>2400</integer>"
            "</dict></plist>";
        rc = call_method(g_conn1, IOSURFACE_SEL_CREATE, NULL, 0,
                         (const uint8_t *)no_width,
                         (uint32_t)strlen(no_width), 3016, 2, &res);
        CHECK(rc == 1);
        CHECK(res.retcode == kIOReturnBadArgument);
        rc = call_method(g_conn1, IOSURFACE_SEL_CREATE, NULL, 0,
                         (const uint8_t *)zero_width,
                         (uint32_t)strlen(zero_width), 3016, 2, &res);
        CHECK(rc == 1);
        CHECK(res.retcode == kIOReturnBadArgument);
        rc = call_method(g_conn1, IOSURFACE_SEL_CREATE, NULL, 0,
                         (const uint8_t *)"hello", 5, 3016, 2, &res);
        CHECK(rc == 1);
        CHECK(res.retcode == kIOReturnBadArgument);
        /* Oversize create: beyond the limits. */
        {
            static const char huge[] =
                "<plist version=\"1.0\"><dict>"
                "<key>Width</key><integer>20000</integer>"
                "<key>Height</key><integer>2400</integer>"
                "</dict></plist>";
            rc = call_method(g_conn1, IOSURFACE_SEL_CREATE, NULL, 0,
                             (const uint8_t *)huge,
                             (uint32_t)strlen(huge), 3016, 2, &res);
            CHECK(rc == 1);
            CHECK(res.retcode == kIOReturnBadArgument);
        }
    }
    /* Open on a bogus service port, and iterator_next on a bogus
     * iterator port: InvalidArgument. */
    rc = mig_call(0x9999, IOKIT_MIG_SERVICE_OPEN_EXTENDED, NULL, 0,
                  &rep, NULL);
    CHECK(rc == 1);
    CHECK(rep.retcode == KERN_INVALID_ARGUMENT);
    rc = mig_call(0x9999, IOKIT_MIG_ITERATOR_NEXT, NULL, 0, &rep,
                  NULL);
    CHECK(rc == 1);
    CHECK(rep.retcode == KERN_INVALID_ARGUMENT);
    /* Close the second connection, then use it: InvalidArgument. */
    if (g_conn2 != MACH_PORT_NULL) {
        uint64_t in[1];
        in[0] = 1;
        rc = mig_call(g_conn2, IOKIT_MIG_SERVICE_CLOSE, NULL, 0,
                      &rep, NULL);
        CHECK(rc == 1);
        CHECK(rep.retcode == kIOReturnSuccess);
        rc = call_method(g_conn2, IOSURFACE_SEL_GET_SEED, in, 1,
                         NULL, 0, 0, 2, &res);
        CHECK(rc == 1);
        CHECK(res.retcode == KERN_INVALID_ARGUMENT);
        g_conn2 = MACH_PORT_NULL;
    }
    SCEN_END();
}

/* ------------------------------------------------------------------ */
/* Scenario 6: fuzz.                                                   */
/*                                                                     */
/* MIG fuzz: random mutations of one valid create message. The       */
/* msgh_bits word (offsets 0-3) is never mutated: flipping the       */
/* COMPLEX bit would make the parser read a descriptor count from   */
/* the NDR/body area, and a forged OOL descriptor address would be  */
/* dereferenced in-process. On the target the kernel supplies OOL   */
/* addresses, so a forged address cannot occur there; on the host  */
/* it would be a harness artifact, not an implementation bug.      */
/* Descriptor-area fuzzing is therefore covered by the directed    */
/* cases in scenario 2 (a real OOL descriptor) and scenario 5      */
/* (truncated messages), not by random bytes.                       */
/* OSSerialize fuzz: random mutations (and truncations) of a       */
/* writer-built binary dict and of the XML create plist.            */
/* ------------------------------------------------------------------ */

static void scen_6_fuzz(uint32_t iterations) {
    uint32_t i;
    uint32_t mig_ok = 0;
    uint32_t mig_err = 0;
    uint32_t osser_ok = 0;
    uint32_t osser_err = 0;
    printf("SCENARIO 6: fuzz (%u iterations) ... ", iterations);
    SCEN_BEGIN();
    if (g_conn1 != MACH_PORT_NULL) {
        uint8_t seed[4096];
        uint8_t body[2048];
        uint32_t body_len;
        uint32_t seed_len;
        body_len = build_method_body(body, sizeof(body),
                                     IOSURFACE_SEL_CREATE, NULL, 0,
                                     (const uint8_t *)g_create_xml,
                                     (uint32_t)strlen(g_create_xml),
                                     IOSURFACE_CREATE_OUT_SIZE, 2);
        CHECK(body_len > 0);
        seed_len = build_mig_msg(seed, sizeof(seed), g_conn1,
                                 IOKIT_MIG_CONNECT_METHOD, NULL, 0,
                                 body, body_len);
        CHECK(seed_len > 0);
        for (i = 0; i < iterations; i++) {
            uint8_t msg[4096];
            static uint8_t reply[IOKIT_MAX_REPLY];
            uint32_t reply_size = 0;
            uint32_t nflips;
            uint32_t f;
            int rc;
            memcpy(msg, seed, seed_len);
            nflips = 1 + (rng_next() % 8);
            for (f = 0; f < nflips; f++) {
                uint32_t off = 4 + (rng_next() % (seed_len - 4));
                msg[off] = (uint8_t)rng_next();
            }
            rc = iokit_process_msg((const mach_msg_header_t *)msg,
                                   seed_len, reply, sizeof(reply),
                                   &reply_size);
            CHECK(rc == 0 || rc == 1);
            CHECK(reply_size <= IOKIT_MAX_REPLY);
            if (rc == 1 && reply_size >= 36) {
                mig_reply rep;
                CHECK(parse_mig_reply(reply, reply_size,
                                      rd32(msg + 20), &rep) == 0);
                if (rep.retcode == kIOReturnSuccess) mig_ok++;
                else mig_err++;
            } else if (rc == 1 && reply_size == 0) {
                mig_err++; /* one-way: reply port mutated to NULL */
            }
        }
    } else {
        printf("(MIG fuzz skipped: no connection) ");
    }
    {
        uint8_t seed[512];
        osser_writer w;
        uint32_t seed_len = 0;
        if (osser_w_init(&w, seed, sizeof(seed)) == OSSER_ERR_OK &&
            osser_w_begin_dict(&w, 3) == OSSER_ERR_OK &&
            osser_w_key(&w, "Width") == OSSER_ERR_OK &&
            osser_w_u32(&w, 1080) == OSSER_ERR_OK &&
            osser_w_key(&w, "Name") == OSSER_ERR_OK &&
            osser_w_string(&w, "Test") == OSSER_ERR_OK &&
            osser_w_key(&w, "Nested") == OSSER_ERR_OK &&
            osser_w_begin_array(&w, 2) == OSSER_ERR_OK &&
            osser_w_u64(&w, 42) == OSSER_ERR_OK &&
            osser_w_bool(&w, 1) == OSSER_ERR_OK &&
            osser_w_end_array(&w) == OSSER_ERR_OK &&
            osser_w_end_dict(&w) == OSSER_ERR_OK) {
            seed_len = osser_w_len(&w);
        }
        CHECK(seed_len > 0);
        for (i = 0; i < iterations; i++) {
            uint8_t blob[512];
            uint32_t len = seed_len;
            uint32_t nflips;
            uint32_t f;
            osser_value *root = NULL;
            int rc;
            memcpy(blob, seed, seed_len);
            if ((rng_next() & 3u) == 0 && len > 8) {
                len = 8 + (rng_next() % (len - 8)); /* truncate */
            }
            nflips = 1 + (rng_next() % 8);
            for (f = 0; f < nflips; f++) {
                blob[rng_next() % len] = (uint8_t)rng_next();
            }
            rc = pool_decode(blob, len, &root);
            CHECK(rc == OSSER_ERR_OK || rc < 0);
            if (rc == OSSER_ERR_OK) osser_ok++;
            else osser_err++;
            rc = pool_decode_auto(blob, len, &root);
            CHECK(rc == OSSER_ERR_OK || rc < 0);
            /* The same mutations through the XML path. */
            {
                osser_pool pool;
                osser_value *xroot = NULL;
                uint8_t xblob[1024];
                uint32_t xlen = (uint32_t)strlen(g_create_xml);
                uint32_t xf;
                if (xlen > sizeof(xblob)) xlen = (uint32_t)sizeof(xblob);
                memcpy(xblob, g_create_xml, xlen);
                for (xf = 0; xf < nflips; xf++) {
                    xblob[rng_next() % xlen] = (uint8_t)rng_next();
                }
                pool_reset(&pool);
                rc = osser_xml_decode(xblob, xlen, &pool, &xroot);
                CHECK(rc == OSSER_ERR_OK || rc < 0);
            }
        }
    }
    printf("fuzz: mig ok %u err %u, osser ok %u err %u\n", mig_ok,
           mig_err, osser_ok, osser_err);
    SCEN_END();
}

/* The old fixture parser expects a RetCode in every reply. The real 23G90
 * MIG stubs instead check exact sizes, descriptor types and count offsets. */
typedef union { mach_msg_header_t h; uint8_t bytes[4096]; } metal_msg;
static mach_port_name_t metal_reply_port;
static mach_port_name_t metal_master;

static void metal_rpc(metal_msg *m, mach_port_name_t dest, uint32_t id,
                      uint32_t size, uint32_t reply_size) {
    assert(size <= sizeof(*m) && reply_size + 8 <= sizeof(*m));
    m->h.msgh_bits |= MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE);
    m->h.msgh_remote_port = dest;
    m->h.msgh_local_port = metal_reply_port;
    m->h.msgh_id = id;
    m->h.msgh_size = size;
    uint32_t ndesc = (m->h.msgh_bits & MACH_MSGH_BITS_COMPLEX) ? rd32(m->bytes + 24) : 0;
    assert(ipc_msg2(m, MACH_SEND_MSG | MACH_RCV_MSG | MACH_RCV_TIMEOUT | (UINT64_C(2) << 32),
                    ((uint64_t)size << 32) | m->h.msgh_bits, ((uint64_t)metal_reply_port << 32) | dest,
                    (uint64_t)id << 32, ((uint64_t)metal_reply_port << 32) | ndesc,
                    reply_size + 8, 0) == MACH_MSG_SUCCESS);
    assert((uint32_t)m->h.msgh_id == id + 100 && m->h.msgh_size == reply_size);
    assert(m->h.msgh_remote_port == MACH_PORT_NULL);
}

static uint32_t surface_trap(mach_port_t conn, unsigned index, uint32_t id,
                             uint32_t options, uint32_t *seed) {
    uint32_t kr = lsk_iokit_user_client_trap(conn, index, id, options, (uintptr_t)seed, 0, 0, 0);
    assert(!g_ipc_lock.val);
    return kr;
}

static void test_category_traps(uint32_t id, const uint8_t *status) {
    const uint8_t *counts = status + 0x18;
    const uint64_t category1 = UINT64_C(1) << 32;
    CHECK(rd64(counts) == 0);
    CHECK(surface_trap(g_conn1, 0, id, 1, NULL) == 0 && rd64(counts) == category1);
    CHECK(surface_trap(g_conn1, 0, id, 0, NULL) == 0);
    CHECK(surface_trap(g_conn1, 0, id, 0, NULL) == 0 && rd64(counts) == category1 + 2);
    CHECK(surface_trap(g_conn1, 1, id, 1, NULL) == 0 && rd64(counts) == 2);
    CHECK(surface_trap(g_conn1, 1, id, 1, NULL) == kIOReturnBadArgument); /* no borrow */
    CHECK(surface_trap(g_conn1, 0, id, 2, NULL) == kIOReturnBadArgument);
    CHECK(surface_trap(g_conn1, 1, id, UINT32_MAX, NULL) == kIOReturnBadArgument);
    CHECK(surface_trap(g_conn1, 0, UINT32_MAX, 0, NULL) == kIOReturnNotFound);
    CHECK(surface_trap(g_conn1, 1, 0, 0, NULL) == kIOReturnNotFound);
    CHECK(surface_trap(g_root_port, 0, id, 0, NULL) == KERN_INVALID_NAME);
    uint32_t canary = 0x12345678;
    CHECK(surface_trap(g_conn1, 0, id, 0, &canary) == kIOReturnBadArgument);
    CHECK(canary == 0x12345678 && rd64(counts) == 2);
    CHECK(surface_trap(g_conn1, 1, id, 0, NULL) == 0 && rd64(counts) == 1);
    CHECK(surface_trap(g_conn1, 1, id, 0, NULL) == 0 && rd64(counts) == 0);
    CHECK(surface_trap(g_conn1, 1, id, 0, NULL) == kIOReturnBadArgument && rd64(counts) == 0);
}

static void test_surface_traps(uint32_t id, uint8_t *status, uint8_t *pixels) {
    trap_output.before = 0xa5a5a5a5;
    trap_output.seed = ~0u;
    trap_output.after = 0x5a5a5a5a;
    CHECK(IOKIT_USER_CLIENT_TRAP == -100);
    CHECK(surface_trap(g_conn1, 2, id, 0, &trap_output.seed) == 0 && trap_output.seed == 0);
    for (unsigned i = 0; i < 64 * 64; i++) wr32(pixels + 4 * i, 0xff291737);
    CHECK(surface_trap(g_conn1, 2, id, 1, NULL) == 0); /* nested read */
    CHECK(surface_trap(g_conn1, 3, id, 1, &trap_output.seed) == 0 && trap_output.seed == 0);
    CHECK(surface_trap(g_conn1, 5, id, 0, NULL) == kIOReturnBusy);
    CHECK(surface_trap(g_conn1, 3, id, 0, NULL) == 0 && rd32(status + 0xc) == 1);
    CHECK(surface_trap(g_conn1, 2, id, 2, NULL) == 0); /* AvoidSync is writable */
    CHECK(surface_trap(g_conn1, 3, id, 2, (uint32_t *)(uintptr_t)1) == kIOReturnVMError);
    CHECK(rd32(status + 0xc) == 1 && surface_trap(g_conn1, 5, id, 0, NULL) == kIOReturnBusy);
    CHECK(surface_trap(g_conn1, 3, id, 2, &trap_output.seed) == 0 && trap_output.seed == 2);
    CHECK(surface_trap(g_conn1, 2, id, 1, &trap_output.seed) == 0 && trap_output.seed == 2);
    unsigned matches = 0;
    for (unsigned i = 0; i < 64 * 64; i++) matches += rd32(pixels + 4 * i) == 0xff291737;
    CHECK(matches == 4096);
    CHECK(surface_trap(g_conn1, 3, id, 1, NULL) == 0 && rd32(status + 0xc) == 2);
    CHECK(surface_trap(g_conn1, 2, UINT32_MAX, 0, &trap_output.seed) == kIOReturnNotFound);
    CHECK(surface_trap(g_conn1, 3, 0, 0, &trap_output.seed) == kIOReturnNotFound);
    CHECK(surface_trap(g_root_port, 2, id, 0, NULL) == KERN_INVALID_NAME);
    CHECK(surface_trap(MACH_PORT_NULL, 2, id, 0, &trap_output.seed) == KERN_INVALID_NAME);
    CHECK(lsk_iokit_user_client_trap(g_conn1, 2, (UINT64_C(1) << 32) | id, 0,
                                     (uintptr_t)&trap_output.seed, 0, 0, 0) == kIOReturnBadArgument);
    CHECK(surface_trap(g_conn1, 36, id, 0, NULL) == kIOReturnUnsupported); /* not an external method */
    CHECK(surface_trap(g_conn1, 2, id, 0, (uint32_t *)(uintptr_t)1) == kIOReturnVMError);
    CHECK(trap_output.before == 0xa5a5a5a5 && trap_output.after == 0x5a5a5a5a && trap_output.seed == 2);
}

static void test_native_set_value(uint32_t id, uint8_t *status) {
    method_result r;
    uint8_t in[512];
    uint8_t get_in[96];
    osser_value *root = NULL;

    CHECK(rd32(status + 0xc) == 2u);
    CHECK(rd32(status + 0x20) == 0u);

    /* 1. Authentic 23G90 sel 9 byte-replay: 12-byte header with uninitialized
     * bytes +4..+11, binary IOCFSerialize [CFNumber(32-bit, 8-byte body),
     * CFString key], 4-byte seed out = (0 | 1) + 2 = 3. */
    memset(in, 0xde, sizeof(in));
    wr32(in + 0, id);
    {
        static const uint8_t iocf_num_key[] = {
            0xd3, 0x00, 0x00, 0x00,             /* signature */
            0x02, 0x00, 0x00, 0x82,             /* array[2] | EndCollection */
            0x20, 0x00, 0x00, 0x04,             /* CFNumber 32-bit (8-byte IOCF payload) */
            0x2a, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, /* value = 42 */
            0x0c, 0x00, 0x00, 0x89,             /* string len=12 | EndCollection */
            'N', 'u', 'm', 'V', 'a', 'l', 'u', 'e', 'K', 'e', 'y', '1',
        };
        memcpy(in + 12, iocf_num_key, sizeof(iocf_num_key));
        CHECK(call_method(g_conn1, IOSURFACE_SEL_SET_VALUE, NULL, 0,
                          in, 12u + (uint32_t)sizeof(iocf_num_key), 4, 0, &r) == 1);
        CHECK(r.retcode == kIOReturnSuccess && r.inband_len == 4);
        if (r.inband_len == 4) CHECK(rd32(r.inband) == 3u);
        CHECK(rd32(status + 0x20) == 3u);
        CHECK(rd32(status + 0xc) == 2u); /* pixel seed unchanged */

        wr64(get_in + 0, id);
        memcpy(get_in + 8, "NumValueKey1", 13);
        CHECK(call_method(g_conn1, IOSURFACE_SEL_GET_VALUE, NULL, 0,
                          get_in, 21, 256, 0, &r) == 1 && r.retcode == kIOReturnSuccess);
        if (r.inband_len >= 4) {
            uint64_t v = 0;
            CHECK(pool_decode(r.inband + 4, rd32(r.inband), &root) == OSSER_ERR_OK);
            CHECK(root && osser_as_uint64(root, &v) == OSSER_ERR_OK && v == 42u);
        }
    }

    /* 2. String value + string key: verify [value, key] order is unambiguous
     * when both array items are strings. Seed advances (3 | 1) + 2 = 5. */
    {
        uint32_t p = 12;
        memset(in, 0x55, sizeof(in));
        wr32(in + 0, id);
        wr32(in + p, 0xd3); p += 4;
        wr32(in + p, 0x82000002u); p += 4;
        /* items[0] = value "kCGColorSpaceSRGB" (17 bytes, pad to 20) */
        wr32(in + p, 0x09000011u); p += 4;
        memcpy(in + p, "kCGColorSpaceSRGB\0\0\0", 20); p += 20;
        /* items[1] = key "IOSurfaceColorSpace" (symbol with trailing NUL: 20 bytes) */
        wr32(in + p, 0x88000014u); p += 4;
        memcpy(in + p, "IOSurfaceColorSpace", 20); p += 20;
        CHECK(call_method(g_conn1, IOSURFACE_SEL_SET_VALUE, NULL, 0,
                          in, p, 4, 0, &r) == 1);
        CHECK(r.retcode == kIOReturnSuccess && r.inband_len == 4);
        if (r.inband_len == 4) CHECK(rd32(r.inband) == 5u);
        CHECK(rd32(status + 0x20) == 5u);

        wr64(get_in + 0, id);
        memcpy(get_in + 8, "IOSurfaceColorSpace", 20);
        CHECK(call_method(g_conn1, IOSURFACE_SEL_GET_VALUE, NULL, 0,
                          get_in, 28, 256, 0, &r) == 1 && r.retcode == kIOReturnSuccess);
        if (r.inband_len >= 4) {
            const uint8_t *sbytes = NULL;
            uint32_t slen = 0;
            CHECK(pool_decode(r.inband + 4, rd32(r.inband), &root) == OSSER_ERR_OK);
            CHECK(root && osser_as_string(root, &sbytes, &slen) == OSSER_ERR_OK);
            CHECK(slen == 17u && memcmp(sbytes, "kCGColorSpaceSRGB", 17) == 0);
        }
        /* Value must not have been mistaken for the key. */
        memcpy(get_in + 8, "kCGColorSpaceSRGB", 18);
        CHECK(call_method(g_conn1, IOSURFACE_SEL_GET_VALUE, NULL, 0,
                          get_in, 26, 256, 0, &r) == 1 && r.retcode == kIOReturnNotFound);
    }

    /* 3. Data value (ICC bytes) + symbol key at +12 (overwrites IOSurfaceColorSpace
     * from string to data). Seed = (5 | 1) + 2 = 7. */
    {
        static const uint8_t icc[8] = {0x00, 0x01, 0x02, 0x03, 0xaa, 0xbb, 0xcc, 0xdd};
        uint32_t p = 12;
        memset(in, 0x77, sizeof(in));
        wr32(in + 0, id);
        wr32(in + p, 0xd3); p += 4;
        wr32(in + p, 0x82000002u); p += 4;
        wr32(in + p, 0x0a000008u); p += 4; /* CFData 8 bytes */
        memcpy(in + p, icc, 8); p += 8;
        wr32(in + p, 0x88000014u); p += 4; /* symbol "IOSurfaceColorSpace\0" (20 bytes) */
        memcpy(in + p, "IOSurfaceColorSpace", 20); p += 20;
        CHECK(call_method(g_conn1, IOSURFACE_SEL_SET_VALUE, NULL, 0,
                          in, p, 4, 0, &r) == 1);
        CHECK(r.retcode == kIOReturnSuccess && r.inband_len == 4);
        if (r.inband_len == 4) CHECK(rd32(r.inband) == 7u);
        CHECK(rd32(status + 0x20) == 7u);

        wr64(get_in + 0, id);
        memcpy(get_in + 8, "IOSurfaceColorSpace", 20);
        CHECK(call_method(g_conn1, IOSURFACE_SEL_GET_VALUE, NULL, 0,
                          get_in, 28, 256, 0, &r) == 1 && r.retcode == kIOReturnSuccess);
        if (r.inband_len >= 4) {
            CHECK(pool_decode(r.inband + 4, rd32(r.inband), &root) == OSSER_ERR_OK);
            CHECK(root && root->type == OSSER_DATA && root->len == 8 &&
                  memcmp(root->bytes, icc, 8) == 0);
        }
    }

    /* 4. Count-1 [dict] batch set (when key == NULL in _IOSurfaceClientSetValue):
     * applies new + updated keys and skips "CreationProperties". Seed = (7 | 1) + 2 = 9. */
    {
        uint32_t p = 12;
        memset(in, 0x99, sizeof(in));
        wr32(in + 0, id);
        wr32(in + p, 0xd3); p += 4;
        wr32(in + p, 0x82000001u); p += 4; /* array[1] */
        wr32(in + p, 0x81000003u); p += 4; /* dict[3] */
        /* Entry 0: "BatchA" -> 111 (new key, fills slot 16/16) */
        wr32(in + p, 0x08000007u); p += 4;
        memcpy(in + p, "BatchA\0", 8); p += 8;
        wr32(in + p, 0x04000020u); p += 4;
        wr64(in + p, 111u); p += 8;
        /* Entry 1: "CreationProperties" -> 999 (must be skipped) */
        wr32(in + p, 0x08000013u); p += 4; /* 19 bytes incl NUL, pad to 20 */
        memcpy(in + p, "CreationProperties\0", 20); p += 20;
        wr32(in + p, 0x04000020u); p += 4;
        wr64(in + p, 999u); p += 8;
        /* Entry 2: "NumValueKey1" -> "ok" (updates existing key) */
        wr32(in + p, 0x0800000du); p += 4; /* 13 bytes incl NUL, pad to 16 */
        memcpy(in + p, "NumValueKey1\0\0\0", 16); p += 16;
        wr32(in + p, 0x89000002u); p += 4;
        memcpy(in + p, "ok\0", 4); p += 4;
        CHECK(call_method(g_conn1, IOSURFACE_SEL_SET_VALUE, NULL, 0,
                          in, p, 4, 0, &r) == 1);
        CHECK(r.retcode == kIOReturnSuccess && r.inband_len == 4);
        if (r.inband_len == 4) CHECK(rd32(r.inband) == 9u);
        CHECK(rd32(status + 0x20) == 9u);

        wr64(get_in + 0, id);
        memcpy(get_in + 8, "BatchA", 7);
        CHECK(call_method(g_conn1, IOSURFACE_SEL_GET_VALUE, NULL, 0,
                          get_in, 15, 256, 0, &r) == 1 && r.retcode == kIOReturnSuccess);
        if (r.inband_len >= 4) {
            uint64_t v = 0;
            CHECK(pool_decode(r.inband + 4, rd32(r.inband), &root) == OSSER_ERR_OK);
            CHECK(root && osser_as_uint64(root, &v) == OSSER_ERR_OK && v == 111u);
        }
        memcpy(get_in + 8, "NumValueKey1", 13);
        CHECK(call_method(g_conn1, IOSURFACE_SEL_GET_VALUE, NULL, 0,
                          get_in, 21, 256, 0, &r) == 1 && r.retcode == kIOReturnSuccess);
        if (r.inband_len >= 4) {
            const uint8_t *sbytes = NULL;
            uint32_t slen = 0;
            CHECK(pool_decode(r.inband + 4, rd32(r.inband), &root) == OSSER_ERR_OK);
            CHECK(root && osser_as_string(root, &sbytes, &slen) == OSSER_ERR_OK &&
                  slen == 2u && memcmp(sbytes, "ok", 2) == 0);
        }
        memcpy(get_in + 8, "CreationProperties", 19);
        CHECK(call_method(g_conn1, IOSURFACE_SEL_GET_VALUE, NULL, 0,
                          get_in, 27, 256, 0, &r) == 1 && r.retcode == kIOReturnNotFound);
    }

    /* 5. Malformed and bounds-checked sel 9 inputs: must fail cleanly without
     * mutating the values seed (stays 9). */
    /* Too short (0, 4, 12 bytes with no payload). */
    CHECK(call_method(g_conn1, IOSURFACE_SEL_SET_VALUE, NULL, 0, in, 0, 4, 0, &r) == 1 &&
          r.retcode == kIOReturnBadArgument);
    wr32(in + 0, id);
    CHECK(call_method(g_conn1, IOSURFACE_SEL_SET_VALUE, NULL, 0, in, 4, 4, 0, &r) == 1 &&
          r.retcode == kIOReturnBadArgument);
    memset(in + 4, 0, 8);
    CHECK(call_method(g_conn1, IOSURFACE_SEL_SET_VALUE, NULL, 0, in, 12, 4, 0, &r) == 1 &&
          r.retcode == kIOReturnBadArgument);
    /* Truncated binary payload at +12. */
    wr32(in + 12, 0xd3);
    wr32(in + 16, 0x82000002u);
    CHECK(call_method(g_conn1, IOSURFACE_SEL_SET_VALUE, NULL, 0, in, 20, 4, 0, &r) == 1 &&
          r.retcode == kIOReturnBadArgument);
    /* Root is a dict instead of an array. */
    wr32(in + 12, 0xd3);
    wr32(in + 16, 0x81000000u);
    CHECK(call_method(g_conn1, IOSURFACE_SEL_SET_VALUE, NULL, 0, in, 20, 4, 0, &r) == 1 &&
          r.retcode == kIOReturnBadArgument);
    /* Array count 0. */
    wr32(in + 12, 0xd3);
    wr32(in + 16, 0x82000000u);
    CHECK(call_method(g_conn1, IOSURFACE_SEL_SET_VALUE, NULL, 0, in, 20, 4, 0, &r) == 1 &&
          r.retcode == kIOReturnBadArgument);
    /* Count-1 array with non-dict element (number). */
    wr32(in + 12, 0xd3);
    wr32(in + 16, 0x82000001u);
    wr32(in + 20, 0x84000020u);
    wr64(in + 24, 7u);
    CHECK(call_method(g_conn1, IOSURFACE_SEL_SET_VALUE, NULL, 0, in, 32, 4, 0, &r) == 1 &&
          r.retcode == kIOReturnBadArgument);
    /* Count-2 array at +12 with reversed [string, number] (items[1] not string). */
    {
        uint32_t p = 12;
        wr32(in + p, 0xd3); p += 4;
        wr32(in + p, 0x82000002u); p += 4;
        wr32(in + p, 0x09000003u); p += 4;
        memcpy(in + p, "Key\0", 4); p += 4;
        wr32(in + p, 0x84000020u); p += 4;
        wr64(in + p, 99u); p += 8;
        CHECK(call_method(g_conn1, IOSURFACE_SEL_SET_VALUE, NULL, 0, in, p, 4, 0, &r) == 1 &&
              r.retcode == kIOReturnBadArgument);
    }
    /* Empty key string at +12. */
    {
        uint32_t p = 12;
        wr32(in + p, 0xd3); p += 4;
        wr32(in + p, 0x82000002u); p += 4;
        wr32(in + p, 0x04000020u); p += 4;
        wr64(in + p, 99u); p += 8;
        wr32(in + p, 0x89000000u); p += 4; /* empty string */
        CHECK(call_method(g_conn1, IOSURFACE_SEL_SET_VALUE, NULL, 0, in, p, 4, 0, &r) == 1 &&
              r.retcode == kIOReturnBadArgument);
    }
    /* Non-zero struct_out_cap < 4 must be rejected before mutating seed. */
    {
        uint32_t p = 12;
        wr32(in + 0, id);
        wr32(in + p, 0xd3); p += 4;
        wr32(in + p, 0x82000002u); p += 4;
        wr32(in + p, 0x04000020u); p += 4;
        wr64(in + p, 77u); p += 8;
        wr32(in + p, 0x89000004u); p += 4;
        memcpy(in + p, "Cap2", 4); p += 4;
        CHECK(call_method(g_conn1, IOSURFACE_SEL_SET_VALUE, NULL, 0, in, p, 2, 0, &r) == 1 &&
              r.retcode == kIOReturnBadArgument);
        /* Unknown surface ID -> kIOReturnNotFound. */
        wr32(in + 0, 0x7fffffffu);
        CHECK(call_method(g_conn1, IOSURFACE_SEL_SET_VALUE, NULL, 0, in, p, 4, 0, &r) == 1 &&
              r.retcode == kIOReturnNotFound);
    }
    CHECK(rd32(status + 0x20) == 9u);
    CHECK(rd32(status + 0xc) == 2u);
}

static void test_corevideo_recycling(uint32_t id, uint8_t *status) {
    method_result r;
    uint8_t in[36] = {0};
    memset(in, 0x7d, 12); /* unused header, not a surface id */
    wr32(in + 12, 0xd3);
    wr32(in + 16, 0x82000001); /* [ "BatchA" ] */
    wr32(in + 20, 0x89000006);
    memcpy(in + 24, "BatchA", 6);
    CHECK(call_method(g_conn1, IOSURFACE_SEL_SET_CV_KEYS, NULL, 0, in, 32, 0, 0, &r) && !r.retcode);
    wr32(in + 20, 0x84000020); /* a number is not a key; keep previous registration */
    CHECK(call_method(g_conn1, IOSURFACE_SEL_SET_CV_KEYS, NULL, 0, in, 32, 0, 0, &r) &&
          r.retcode == kIOReturnBadArgument);

    status[0x34] = status[0x54] = 8; /* first byte of fields 0 and 1 */
    CHECK(surface_trap(g_conn1, IOSURFACE_TRAP_REMOVE_BULK_ATTACHMENTS, id, 1, NULL) == 0);
    CHECK(status[0x34] == 0 && status[0x54] == 8);
    CHECK(lsk_iokit_user_client_trap(g_conn1, IOSURFACE_TRAP_REMOVE_CV_VALUES, id, 1, 0, 0, 0, 0) == kIOReturnVMError);
    CHECK(rd32(status + 0x20) == 9 && status[0x54] == 8);
    CHECK(lsk_iokit_user_client_trap(g_conn1, IOSURFACE_TRAP_REMOVE_CV_VALUES, id,
                                    (uintptr_t)&trap_output.seed, 0, 0, 0, 0) == 0);
    CHECK(trap_output.seed == 11 && rd32(status + 0x20) == 11 && status[0x54] == 0);
    wr64(in, id);
    memcpy(in + 8, "BatchA", 7);
    CHECK(call_method(g_conn1, IOSURFACE_SEL_GET_VALUE, NULL, 0, in, 15, 256, 0, &r) &&
          r.retcode == kIOReturnNotFound);
    memcpy(in + 8, "NumValueKey1", 13);
    CHECK(call_method(g_conn1, IOSURFACE_SEL_GET_VALUE, NULL, 0, in, 21, 256, 0, &r) && !r.retcode);
    CHECK(lsk_iokit_user_client_trap(g_conn1, IOSURFACE_TRAP_REMOVE_CV_VALUES, id,
                                    (uintptr_t)&trap_output.seed, 0, 0, 0, 0) == 0 && trap_output.seed == 11);
}

static void test_native_surface(void) {
    static const struct { const char *key; unsigned bits; uint32_t value; } properties[] = {
        {"IOSurfaceWidth", 16, 64}, {"IOSurfaceHeight", 32, 64}, {"IOSurfaceOffset", 8, 16},
        {"IOSurfacePixelFormat", 32, 0x42475241}, {"IOSurfaceBytesPerRow", 64, 256},
    };
    printf("23G90 create/lookup/traps: mapped BGRA, shared seed and client release ... ");
    SCEN_BEGIN();
    const uint32_t before = iosurface_surface_count();
    /* Independent IOCFSerialize fixture. Symbol counts include NUL. Numeric
     * payloads occupy eight bytes regardless of the declared CFNumber width. */
    uint8_t dict[256] = {0};
    wr32(dict, 0xd3);
    wr32(dict + 4, 0x81000005);
    unsigned n = 8;
    for (unsigned i = 0; i < 5; i++) {
        uint32_t length = (uint32_t)strlen(properties[i].key) + 1;
        wr32(dict + n, 0x08000000 | length);
        memcpy(dict + n + 4, properties[i].key, length);
        n += 4 + ((length + 3) & ~3u);
        wr32(dict + n, (i == 4 ? 0x84000000 : 0x04000000) | properties[i].bits);
        wr64(dict + n + 4, properties[i].value);
        n += 12;
    }
    assert(n <= sizeof(dict));
    uint64_t parent = 0;
    method_result r;
    CHECK(call_method(g_conn1, 0, &parent, 1, dict, n, 0xc67, 0, &r) == 1 && r.retcode != 0);
    CHECK(iosurface_surface_count() == before);
    metal_msg m = {0};
    metal_reply_port = ipc_mach_reply_port();
    wr32(m.bytes + 28, 1);
    wr32(m.bytes + 36, 1); /* selector 0, scalar input = [parent 0] */
    wr32(m.bytes + 48, n);
    memcpy(m.bytes + 52, dict, n);
    wr32(m.bytes + 68 + n, 0xc68);
    m.h.msgh_id = 2865;
    m.h.msgh_remote_port = g_conn1;
    m.h.msgh_local_port = metal_reply_port;
    m.h.msgh_size = 92 + n;
    uint8_t short_reply[36];
    uint32_t reply_size = 0;
    CHECK(iokit_process_msg(&m.h, m.h.msgh_size, short_reply, sizeof(short_reply), &reply_size) == 1);
    CHECK(reply_size == sizeof(short_reply) && rd32(short_reply + 32) == KERN_NO_SPACE);
    CHECK(iosurface_surface_count() == before);
    metal_rpc(&m, g_conn1, 2865, 92 + n, 52 + 0xc68);
    const uint8_t *out = m.bytes + 40;
    CHECK(rd32(m.bytes + 32) == 0 && rd32(m.bytes + 36) == 0xc68);
    CHECK(rd32(out + 0xc68) == 0 && rd64(out + 0xc6c) == 0);
    uint64_t id = rd32(out + 0x18);
    uint8_t *base = (uint8_t *)(uintptr_t)rd64(out);
    uint8_t *status = (uint8_t *)(uintptr_t)rd64(out + 8);
    uint8_t *times = (uint8_t *)(uintptr_t)rd64(out + 16);
    const uint64_t size = 16 + 256 * 64;
    CHECK(id && base && status && times);
    if (!id || !base || !status || !times) { SCEN_END(); return; }
    CHECK(rd64(out + 0x20) == size && rd64(out + 0x50) == size);
    CHECK(rd64(out + 0x28) == 64 && rd64(out + 0x30) == 64 && rd64(out + 0x38) == 256);
    CHECK(rd64(out + 0x40) == 16 && rd32(out + 0x48) == 0x42475241);
    CHECK(rd32(out + 0x58) == 0 && rd32(out + 0x60) == 0x01010004);
    CHECK(rd32(out + 0x64) == 0 && rd32(out + 0x68) == 0 && rd32(out + 0x74) == 1);
    CHECK(rd64(out + 0xa0) == 16 && rd64(out + 0xa8) == 256 && out[0xf4] == 0);
    static const uint8_t zeros[0xc68 - 0x120];
    CHECK(memcmp(out + 0x120, zeros, sizeof(zeros)) == 0);
    CHECK(rd32(status + 0xc) == 0 && rd64(times + 0x28) == 0);
    test_category_traps((uint32_t)id, status);
    test_surface_traps((uint32_t)id, status, base + 16);
    test_native_set_value((uint32_t)id, status);
    test_corevideo_recycling((uint32_t)id, status);
    CHECK(call_method(g_conn1, 4, &id, 1, NULL, 0, 0xc68, 0, &r) == 1 && !r.retcode && r.inband_len == 0xc68);
    if (r.inband_len == 0xc68) {
        CHECK(rd64(r.inband) == (uintptr_t)base && rd32(r.inband + 0x18) == id);
        CHECK(rd32(r.inband + 0x68) == 2 && rd64(r.inband + 8) == (uintptr_t)status);
        CHECK(base[0] == 0 && base[16] == 0x37 && base[size - 1] == 0xff);
    }
    CHECK(surface_trap(g_conn1, 4, id, 0, NULL) == 0);
    CHECK(surface_trap(g_conn1, 5, id, 0, NULL) == 0 && iosurface_surface_count() == before + 1);
    CHECK(surface_trap(g_conn1, 5, id, 0, NULL) == 0 && iosurface_surface_count() == before);
    CHECK(surface_trap(g_conn1, 2, id, 0, NULL) == kIOReturnNotFound);
    CHECK(ipc_port_destroy(ipc_task_self(), metal_reply_port) == KERN_SUCCESS);
    SCEN_END();
}

static void test_native_planes(void) {
    static const char xml[] = "<dict><key>IOSurfaceWidth</key><integer>16</integer>"
        "<key>IOSurfaceHeight</key><integer>8</integer><key>IOSurfacePlaneInfo</key><array>"
        "<dict><key>IOSurfacePlaneBytesPerRow</key><integer>32</integer></dict>"
        "<dict><key>IOSurfacePlaneWidth</key><integer>8</integer><key>IOSurfacePlaneHeight</key><integer>4</integer>"
        "<key>IOSurfacePlaneBytesPerRow</key><integer>16</integer><key>IOSurfacePlaneBytesPerElement</key><integer>2</integer>"
        "<key>IOSurfacePlaneOffset</key><integer>576</integer></dict></array></dict>";
    printf("23G90 plane array: two pitches, offsets, extent and port lookup ... ");
    SCEN_BEGIN();
    method_result r;
    uint64_t parent = 0;
    CHECK(call_method(g_conn1, 0, &parent, 1, (const uint8_t *)xml, sizeof(xml) - 1, 0xc68, 0, &r) == 1);
    CHECK(r.retcode == 0 && r.inband_len == 0xc68);
    if (r.inband_len != 0xc68) { SCEN_END(); return; }
    const uint8_t *p = r.inband + 0x88, *q = p + 0x98;
    uint64_t id = rd32(r.inband + 0x18);
    uint8_t *base = (uint8_t *)(uintptr_t)rd64(r.inband);
    CHECK(rd32(r.inband + 0x58) == 2 && rd64(r.inband + 0x20) == 640);
    CHECK(rd64(p) == 16 && rd64(p + 8) == 8 && rd64(p + 0x18) == 0);
    CHECK(rd64(p + 0x20) == 32 && rd64(p + 0x28) == 256 && rd32(p + 0x30) == 0x01010001);
    CHECK(rd64(q) == 8 && rd64(q + 8) == 4 && rd64(q + 0x18) == 576);
    CHECK(rd64(q + 0x20) == 16 && rd64(q + 0x28) == 64 && rd32(q + 0x30) == 0x01010002);
    base[rd64(q + 0x18) + rd64(q + 0x28) - 1] = 0x5e;
    CHECK(call_method(g_conn1, 35, &id, 1, NULL, 0, 0, 1, &r) == 1 && !r.retcode);
    uint64_t port = r.scalars[0];
    CHECK(call_method(g_conn1, 34, &port, 1, NULL, 0, 0xc68, 0, &r) == 1 && !r.retcode);
    CHECK(r.inband_len == 0xc68 && rd64(r.inband) == UINT64_MAX && rd32(r.inband + 0x18) == id);
    CHECK(surface_trap(g_conn1, 4, id, 0, NULL) == 0 && surface_trap(g_conn1, 5, id, 0, NULL) == 0);
    CHECK(call_method(g_conn1, 34, &port, 1, NULL, 0, 0xc68, 0, &r) == 1 && !r.retcode);
    CHECK(r.inband_len == 0xc68 && rd64(r.inband) == (uintptr_t)base && base[639] == 0x5e);
    CHECK(surface_trap(g_conn1, 5, id, 0, NULL) == 0); /* constructor failed, no trap 4 */
    CHECK(call_method(g_conn1, 34, &port, 1, NULL, 0, 0xc68, 0, &r) == 1 && !r.retcode);
    CHECK(r.inband_len == 0xc68 && rd64(r.inband) == (uintptr_t)base);
    CHECK(surface_trap(g_conn1, 4, id, 0, NULL) == 0 && surface_trap(g_conn1, 5, id, 0, NULL) == 0);
    /* Drop the fixture's port-held reference. */
    CHECK(call_method(g_conn1, 1, &id, 1, NULL, 0, 0, 0, &r) == 1 && !r.retcode);
    const uint32_t before = iosurface_surface_count();
    static const char overflow[] = "<dict><key>IOSurfaceWidth</key><integer>1</integer>"
        "<key>IOSurfaceHeight</key><integer>2</integer><key>IOSurfacePlaneInfo</key><array><dict>"
        "<key>IOSurfacePlaneOffset</key><integer>4294967295</integer></dict></array></dict>";
    CHECK(call_method(g_conn1, 0, &parent, 1, (const uint8_t *)overflow, sizeof(overflow) - 1, 0xc68, 0, &r) == 1);
    CHECK(r.retcode == kIOReturnBadArgument && iosurface_surface_count() == before);
    SCEN_END();
}

static mach_port_name_t metal_port(const metal_msg *m) {
    assert(m->h.msgh_bits & MACH_MSGH_BITS_COMPLEX);
    assert(rd32(m->bytes + 24) == 1 && m->bytes[38] == MACH_MSG_TYPE_PORT_SEND);
    assert(m->bytes[39] == MACH_MSG_PORT_DESCRIPTOR);
    return rd32(m->bytes + 28);
}

static mach_port_name_t match_inband(uint32_t id, const char *key, const char *value, int found) {
    metal_msg m = {0};
    /* Independent binary fixture: symbol length includes NUL, string omits it. */
    unsigned key_len = (unsigned)strlen(key) + 1;
    unsigned len = (unsigned)strlen(value);
    unsigned value_tag = 48 + ((key_len + 3) & ~3u);
    unsigned size = value_tag + 4 + ((len + 3) & ~3u);
    assert(size <= sizeof(m));
    wr32(m.bytes + 28, 1); /* NDR int_rep */
    wr32(m.bytes + 32, size - 36);
    wr32(m.bytes + 36, 0xd3);
    wr32(m.bytes + 40, 0x81000001);
    wr32(m.bytes + 44, 0x08000000 | key_len);
    memcpy(m.bytes + 48, key, key_len);
    wr32(m.bytes + value_tag, 0x89000000 | len);
    memcpy(m.bytes + value_tag + 4, value, len);
    metal_rpc(&m, metal_master, id, size, found ? 40 : 36);
    if (found) return metal_port(&m);
    assert(rd32(m.bytes + 32) == kIOReturnNotFound);
    return MACH_PORT_NULL;
}

/* 23G90 io_service_add_notification_bin_64 (IOKit 0x197ed4068) request:
 * wake port descriptor (MAKE_SEND), NDR, io_name_t type, binary matching,
 * one 64-bit async reference. Returns the notification iterator. */
static mach_port_name_t add_notification(const char *type, const char *cls, uint32_t want) {
    metal_msg m = {0};
    mach_port_name_t wake;
    assert(!ipc_port_allocate(ipc_task_self(), MACH_PORT_RIGHT_RECEIVE, &wake));
    m.h.msgh_bits = MACH_MSGH_BITS_COMPLEX;
    wr32(m.bytes + 24, 1);
    wr32(m.bytes + 28, wake);
    m.bytes[38] = MACH_MSG_TYPE_MAKE_SEND;
    m.bytes[39] = MACH_MSG_PORT_DESCRIPTOR;
    m.bytes[44] = 1; /* NDR int_rep */
    unsigned tl = (unsigned)strlen(type) + 1, p = 56;
    wr32(m.bytes + 52, tl);
    memcpy(m.bytes + p, type, tl);
    p += (tl + 3) & ~3u;
    static const char key[] = "IOProviderClass";
    unsigned kl = sizeof(key), vl = (unsigned)strlen(cls);
    unsigned vt = 12 + ((kl + 3) & ~3u), ml = vt + 4 + ((vl + 3) & ~3u); /* objects pad to 4 */
    wr32(m.bytes + p, ml);
    uint8_t *d = m.bytes + p + 4;
    wr32(d, 0xd3);
    wr32(d + 4, 0x81000001);
    wr32(d + 8, 0x08000000 | kl);
    memcpy(d + 12, key, kl);
    wr32(d + vt, 0x89000000 | vl);
    memcpy(d + vt + 4, cls, vl);
    p += 4 + ((ml + 3) & ~3u);
    wr32(m.bytes + p, 1);
    wr32(m.bytes + p + 4, 0x1234);
    p += 12;
    metal_rpc(&m, metal_master, 2884, p, want == 0 ? 40 : 36);
    assert(!ipc_port_destroy(ipc_task_self(), wake));
    if (want) {
        assert(rd32(m.bytes + 32) == want);
        return MACH_PORT_NULL;
    }
    return metal_port(&m);
}

/* 23G90 io_service_add_interest_notification_64 (IOKit 0x197ed7de0):
 * service as destination, wake port, NDR, io_name_t, async refs. */
static mach_port_name_t add_interest(mach_port_name_t service, const char *type, uint32_t want) {
    metal_msg m = {0};
    mach_port_name_t wake;
    assert(!ipc_port_allocate(ipc_task_self(), MACH_PORT_RIGHT_RECEIVE, &wake));
    m.h.msgh_bits = MACH_MSGH_BITS_COMPLEX;
    wr32(m.bytes + 24, 1);
    wr32(m.bytes + 28, wake);
    m.bytes[38] = MACH_MSG_TYPE_MAKE_SEND;
    m.bytes[39] = MACH_MSG_PORT_DESCRIPTOR;
    m.bytes[44] = 1;
    unsigned tl = (unsigned)strlen(type) + 1, p = 56;
    wr32(m.bytes + 52, tl);
    memcpy(m.bytes + p, type, tl);
    p += (tl + 3) & ~3u;
    wr32(m.bytes + p, 1);
    wr32(m.bytes + p + 4, 0x55);
    p += 12;
    metal_rpc(&m, service, 2869, p, want == 0 ? 40 : 36);
    assert(!ipc_port_destroy(ipc_task_self(), wake));
    if (want) {
        assert(rd32(m.bytes + 32) == want);
        return MACH_PORT_NULL;
    }
    return metal_port(&m);
}

static mach_port_name_t metal_match(uint32_t id, const char *cls, int found) {
    return match_inband(id, "IOProviderClass", cls, found);
}

static mach_port_name_t metal_next(mach_port_name_t iter) {
    metal_msg m = {0};
    metal_rpc(&m, iter, 2802, 24, 40);
    return metal_port(&m);
}

static unsigned metal_xml_request(metal_msg *m, const char *cls) {
    int n = snprintf((char *)m->bytes + 40, sizeof(*m) - 40,
        "<dict ID=\"0\"><key>IOProviderClass</key><string ID=\"1\">%s</string></dict>", cls);
    assert(n > 0 && (unsigned)n + 1 < sizeof(*m) - 40);
    wr32(m->bytes + 28, 1); /* NDR */
    wr32(m->bytes + 36, (unsigned)n + 1); /* offset at +32 is zero */
    return 40 + (((unsigned)n + 4) & ~3u);
}

static mach_port_name_t metal_xml_match(const char *cls) {
    metal_msg m = {0};
    unsigned size = metal_xml_request(&m, cls);
    metal_rpc(&m, metal_master, 2804, size, 40);
    return metal_port(&m);
}

static uint64_t metal_entry_id(mach_port_name_t service) {
    metal_msg m = {0};
    metal_rpc(&m, service, 2871, 24, 44);
    assert(!rd32(m.bytes + 32));
    return rd64(m.bytes + 36);
}

static uint32_t metal_properties(mach_port_name_t service, const char *key,
                                 uint64_t capacity, uint32_t expected_error) {
    metal_msg m = {0};
    uint32_t pos = 32;
    if (key) {
        wr32(m.bytes + pos + 4, 1); /* empty plane, including its NUL */
        pos += 12;
        unsigned count = (unsigned)strlen(key) + 1;
        wr32(m.bytes + pos + 4, count);
        memcpy(m.bytes + pos + 8, key, count);
        pos += 8 + ((count + 3) & ~3u) + 4; /* padded key, zero options */
    }
    wr64(m.bytes + pos, (uintptr_t)property_output);
    wr64(m.bytes + pos + 8, capacity);
    memset(property_output, 0xcc, sizeof(property_output));
    metal_rpc(&m, service, key ? 2889 : 2888, pos + 16, expected_error ? 36 : 64);
    if (expected_error) {
        assert(rd32(m.bytes + 32) == expected_error && property_output[0] == 0xcc);
        return 0;
    }
    assert((m.h.msgh_bits & MACH_MSGH_BITS_COMPLEX) && rd32(m.bytes + 24) == 1);
    assert(m.bytes[39] == MACH_MSG_OOL_DESCRIPTOR && !rd64(m.bytes + 28));
    assert(!rd32(m.bytes + 40) && !rd32(m.bytes + 60));
    uint64_t len = rd64(m.bytes + 52);
    assert(len <= capacity && len >= 8 && rd32(property_output) == OSSER_SIGNATURE);
    return (uint32_t)len;
}

static void metal_release(mach_port_name_t port) {
    uint32_t before, after;
    mach_port_t task = ipc_task_self();
    assert(ipc_port_get_refs(task, port, MACH_PORT_RIGHT_SEND, &before) == KERN_SUCCESS);
    assert(ipc_port_deallocate(task, port) == KERN_SUCCESS);
    int kr = ipc_port_get_refs(task, port, MACH_PORT_RIGHT_SEND, &after);
    assert((kr == KERN_INVALID_NAME && before == 1) || (kr == KERN_SUCCESS && after + 1 == before));
}

static void assert_no_clients(void) {
    for (int i = 0; i < MAX_PORTS; i++) assert(!g_ports[i].iokit_owner);
}

static unsigned namespace_entries(void) {
    unsigned n = 0;
    for (int i = 0; i < MAX_ENTRIES; i++) n += !!g_entries[i].in_use;
    return n;
}

static mach_port_name_t metal_connection(mach_port_name_t svc) {
    metal_msg m = {0};
    m.h.msgh_bits = MACH_MSGH_BITS_COMPLEX;
    wr32(m.bytes + 24, 2);
    wr32(m.bytes + 28, ipc_task_self());
    m.bytes[38] = MACH_MSG_TYPE_COPY_SEND;
    m.bytes[51] = MACH_MSG_OOL_DESCRIPTOR;
    m.bytes[60] = m.bytes[72] = 1;
    metal_rpc(&m, svc, 2862, 80, 52);
    assert(!rd32(m.bytes + 48));
    return metal_port(&m);
}

/* Issue the cached client's message shapes, all the way through IPC. Callback
 * and object addresses below are opaque, including the signed high bits. */
static const uint64_t callback_cookie = UINT64_C(0xabcd000100001234);
static const uint64_t listener_cookie = UINT64_C(0x100009876);
static const uint64_t event_cookie = UINT64_C(0x10000babe);
static const uint64_t block_cookie = UINT64_C(0x10000abcd);

static uint32_t event_register(mach_port_t conn, mach_port_t wake, uint32_t refs, uint32_t size) {
    metal_msg m = {0};
    m.h.msgh_bits = MACH_MSGH_BITS_COMPLEX;
    wr32(m.bytes + 24, 1);
    wr32(m.bytes + 28, wake);
    m.bytes[38] = MACH_MSG_TYPE_MAKE_SEND;
    m.bytes[44] = 1; /* NDR */
    wr32(m.bytes + 48, refs);
    wr64(m.bytes + 60, callback_cookie);
    wr64(m.bytes + 68, listener_cookie);
    wr32(m.bytes + 76, 40);
    metal_rpc(&m, conn, 2866, size, refs == 3 && size == 128 ? 52 : 36);
    return rd32(m.bytes + 32);
}

static uint32_t event_method(mach_port_t conn, uint32_t selector, const uint64_t *in,
                             uint32_t ins, uint64_t *out, uint32_t outs, uint32_t expected) {
    metal_msg m = {0};
    m.bytes[28] = 1;
    unsigned size = build_method_body(m.bytes + 32, sizeof(m.bytes) - 32, selector, in, ins, NULL, 0, 0, outs);
    metal_rpc(&m, conn, 2865, 32 + size, 52 + expected * 8);
    CHECK(rd32(m.bytes + 36) == 0 && rd32(m.bytes + 40) == expected);
    for (unsigned i = 0; i < expected; ++i) out[i] = rd64(m.bytes + 44 + i * 8);
    return rd32(m.bytes + 32);
}

static uint32_t event_arm(mach_port_t conn, mach_port_t port, uint64_t value) {
    const uint64_t in[] = {port, listener_cookie, event_cookie, block_cookie, value};
    return event_method(conn, 39, in, 5, NULL, 0, 0);
}

static void event_receive(mach_port_t wake, uint64_t target) {
    metal_msg m = {0};
    CHECK(ipc_msg(&m, MACH_RCV_MSG | MACH_RCV_TIMEOUT | (3u << 24), 0, sizeof(m), wake, 0, 0, NULL, 0) == 0);
    CHECK(m.h.msgh_size == 136 && m.h.msgh_id == 53 && m.h.msgh_local_port == wake && !m.h.msgh_remote_port);
    CHECK(rd32(m.bytes + 24) == 36 && rd32(m.bytes + 28) == 150);
    CHECK(rd64(m.bytes + 32) == 0 && rd64(m.bytes + 40) == callback_cookie && rd64(m.bytes + 48) == listener_cookie);
    CHECK(rd32(m.bytes + 96) == 0 && rd64(m.bytes + 100) == block_cookie && rd64(m.bytes + 108) == event_cookie);
    CHECK(rd64(m.bytes + 116) == target && rd64(m.bytes + 124) == target >> 32);
    CHECK(rd32(m.bytes + 136 + 16) == 1 && rd32(m.bytes + 136 + 40) == 0); /* kernel trailer */
}

struct event_wait_args { mach_port_t conn, port; uint64_t target; unsigned rc; };
static void *event_wait_thread(void *ptr) {
    struct event_wait_args *w = ptr;
    w->rc = lsk_iokit_user_client_trap(w->conn, 6, w->port, w->target, 2000, 0, 0, 0);
    return NULL;
}

static pthread_t start_waiting(struct event_wait_args *w) {
    pthread_t thread;
    pthread_mutex_lock(&event_wait_mutex);
    waiting_for_event = 0;
    assert(!pthread_create(&thread, NULL, event_wait_thread, w));
    while (!waiting_for_event) pthread_cond_wait(&event_wait_cond, &event_wait_mutex);
    pthread_mutex_unlock(&event_wait_mutex);
    return thread;
}

static void test_event_abandoned_create(mach_port_t conn) {
    mach_port_t reply;
    CHECK(!ipc_port_allocate(ipc_task_self(), MACH_PORT_RIGHT_RECEIVE, &reply));
    metal_msg m = {0};
    uint64_t options = 0;
    unsigned size = build_method_body(m.bytes + 32, sizeof(m.bytes) - 32, 36, &options, 1, NULL, 0, 0, 2);
    m.h = (mach_msg_header_t){ .msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE),
        .msgh_size = size + 32, .msgh_id = 2865, .msgh_remote_port = conn, .msgh_local_port = reply };
    CHECK(!ipc_msg(&m, MACH_SEND_MSG, m.h.msgh_size, 0, 0, 0, 0, NULL, 0));
    CHECK(event_mappings == 2);
    CHECK(!ipc_port_destroy(ipc_task_self(), reply));
    CHECK(event_mappings == 0);
}

static void test_surface_events(void) {
    printf("23G90 shared events: real async MIG, timeline, callback queue, lifetime ... ");
    SCEN_BEGIN();
    mach_port_t task = ipc_task_self(), wake = 0;
    metal_reply_port = ipc_mach_reply_port();
    unsigned baseline = namespace_entries();
    mach_port_t conn = metal_connection(iosurface_root_port());
    mach_port_t other = metal_connection(iosurface_root_port());
    CHECK(!ipc_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &wake));
    struct ipc_port *wake_object = ipc_port_from_name(wake);
    uint64_t zero = 0, create[2], info[4];
    test_event_abandoned_create(conn);
    fail_event_mapping = 1;
    CHECK(event_method(conn, 36, &zero, 1, NULL, 2, 0) == kIOReturnNoMemory && !event_mappings);
    fail_event_mapping = 0;
    CHECK(event_method(g_conn1, 36, &zero, 1, NULL, 2, 0) == kIOReturnNotPrivileged); /* foreign owning task */
    uint64_t options = 1;
    CHECK(event_method(conn, 36, &options, 1, NULL, 2, 0) == kIOReturnUnsupported);
    CHECK(event_method(conn, 36, &zero, 1, NULL, 1, 0) == kIOReturnBadArgument && !event_mappings);
    CHECK(!event_method(conn, 36, &zero, 1, create, 2, 2));
    uint64_t port = create[0];
    CHECK(port && create[1] && event_mappings == 2);
    CHECK(!ipc_port_mod_refs(task, port, MACH_PORT_RIGHT_SEND, 1)); /* initWithMachPort: */
    CHECK(!event_method(other, 38, &port, 1, info, 4, 4));
    CHECK(info[0] == 0 && info[1] == create[1] && info[2] && info[3] == 0);
    mach_port_t once = 0;
    int right = 0;
    CHECK(ipc_port_extract_right(task, port, MACH_MSG_TYPE_MAKE_SEND_ONCE, &once, &right) == KERN_INVALID_RIGHT);
    CHECK(!ipc_port_mod_refs(task, port, MACH_PORT_RIGHT_SEND, -1));

    CHECK(event_register(conn, wake, 9, 128) == KERN_INVALID_ARGUMENT);
    CHECK(event_register(conn, wake, 3, 120) == KERN_INVALID_ARGUMENT);
    CHECK(event_register(conn, task, 3, 128) == KERN_INVALID_RIGHT);
    CHECK(event_register(conn, wake, 3, 128) == 0 && wake_object->srights == 1);
    CHECK(event_register(conn, wake, 3, 128) == kIOReturnExclusiveAccess && wake_object->srights == 1);
    CHECK(event_arm(other, port, 1) == kIOReturnBadArgument); /* different user client */
    CHECK(event_arm(conn, conn, 1) == kIOReturnBadArgument); /* wrong kobject */
    const uint64_t target = UINT64_C(0x200000003);
    CHECK(lsk_iokit_user_client_trap(conn, 6, port, target, 2, 0, 0, 0) == kIOReturnTimeout);
    CHECK(!event_arm(conn, port, target));
    CHECK(!ipc_port_peek_size(wake));
    struct event_wait_args wait = {conn, (mach_port_t)port, target, UINT32_MAX};
    pthread_t thread = start_waiting(&wait);
    CHECK(!lsk_iokit_user_client_trap(other, 7, port, target - 1, 0, 0, 0, 0));
    CHECK(!ipc_port_peek_size(wake));
    CHECK(!lsk_iokit_user_client_trap(conn, 7, port, target + 1, 0, 0, 0, 0));
    CHECK(!pthread_join(thread, NULL) && !wait.rc);
    event_receive(wake, target); /* reports the requested threshold even after overshoot */
    CHECK(!lsk_iokit_user_client_trap(conn, 7, port, 1, 0, 0, 0, 0));
    CHECK(*(const uint64_t *)(uintptr_t)info[1] == target + 1 && !ipc_port_peek_size(wake));
    CHECK(!event_arm(conn, port, target));
    event_receive(wake, target);
    uint64_t scalar_signal[] = {port, target};
    CHECK(!event_method(conn, 37, scalar_signal, 2, NULL, 0, 0));

    mach_port_limits_t limit = {1};
    CHECK(!ipc_port_set_attributes(task, wake, MACH_PORT_LIMITS_INFO, &limit, 1));
    CHECK(!event_arm(conn, port, target + 2));
    CHECK(event_arm(conn, port, target + 3) == KERN_RESOURCE_SHORTAGE);
    CHECK(!event_method(conn, 41, &listener_cookie, 1, NULL, 0, 0));
    CHECK(!wake_object->srights && !wake_object->iokit_callouts_reserved);
    CHECK(!lsk_iokit_user_client_trap(conn, 7, port, target + 3, 0, 0, 0, 0));
    CHECK(!ipc_port_peek_size(wake));

    CHECK(!event_register(conn, wake, 3, 128));
    CHECK(!event_arm(conn, port, target + 4));
    CHECK(!ipc_port_destroy(task, wake));
    CHECK(!ipc_port_allocate_name(task, MACH_PORT_RIGHT_RECEIVE, wake)); /* reuse the exact name */
    CHECK(!lsk_iokit_user_client_trap(conn, 7, port, target + 4, 0, 0, 0, 0));
    CHECK(!ipc_port_peek_size(wake) && !ipc_port_from_name(wake)->srights);
    CHECK(event_arm(conn, port, target + 5) == KERN_INVALID_RIGHT);
    CHECK(!event_register(conn, wake, 3, 128));
    CHECK(!event_arm(conn, port, target + 5));
    wait.target = target + 5;
    thread = start_waiting(&wait);
    CHECK(!ipc_port_mod_refs(task, port, MACH_PORT_RIGHT_SEND, -1));
    CHECK(!pthread_join(thread, NULL) && wait.rc == kIOReturnNotFound);
    CHECK(!event_mappings && !ipc_port_from_name(wake)->iokit_callouts_reserved);
    CHECK(lsk_iokit_user_client_trap(conn, 7, port, target + 5, 0, 0, 0, 0) == kIOReturnBadArgument);
    for (unsigned i = 0; i < 160; ++i) {
        CHECK(!event_method(conn, 36, &zero, 1, create, 2, 2));
        CHECK(*(const uint64_t *)(uintptr_t)create[1] == 0);
        CHECK(!ipc_port_mod_refs(task, create[0], MACH_PORT_RIGHT_SEND, -1) && !event_mappings);
    }
    CHECK(!ipc_port_deallocate(task, conn)); /* no explicit close: releases the wake right */
    CHECK(!ipc_port_from_name(wake)->srights);
    CHECK(!event_register(other, wake, 3, 128));
    metal_msg close = {0};
    metal_rpc(&close, other, 2816, 24, 36);
    CHECK(!ipc_port_from_name(wake)->srights && !ipc_port_deallocate(task, other));
    CHECK(!ipc_port_destroy(task, wake) && namespace_entries() == baseline);
    SCEN_END();
}

static void test_iosurface_discovery(void) {
    unsigned baseline = namespace_entries();
    mach_port_name_t root = iosurface_root_port();
    /* Cached IOSurface uses name matching; the class and old matching name
     * must still enumerate the very same registry entry, once per iterator. */
    static const struct { const char *key, *value; } matches[] = {
        {"IONameMatch", "IOCoreSurfaceRoot"},
        {"IOProviderClass", "IOSurfaceRoot"},
        {"IONameMatch", "IOSurfaceRoot"},
    };
    for (unsigned i = 0; i < sizeof(matches) / sizeof(matches[0]); i++) {
        mach_port_name_t iter = match_inband(2881, matches[i].key, matches[i].value, 1);
        mach_port_name_t svc = metal_next(iter);
        assert(svc && svc == root && !metal_next(iter));
        metal_release(iter);
        uint32_t len = metal_properties(svc, "IOClass", sizeof(property_output), 0);
        assert(len == 24 && rd32(property_output + 4) == 0x8900000d &&
               !memcmp(property_output + 8, "IOSurfaceRoot", 13));
        mach_port_name_t conn = metal_connection(svc); /* type 0, real 2862 */
        metal_release(svc);

        /* 23G90 io_connect_method: 84-byte request with no inputs, 40
         * in-band output bytes and no scalar/OOL output. */
        metal_msg m = {0};
        m.bytes[28] = 1;
        wr32(m.bytes + 32, 13);
        wr32(m.bytes + 60, 40);
        metal_rpc(&m, conn, 2865, 84, 92);
        assert(!(m.h.msgh_bits & MACH_MSGH_BITS_COMPLEX));
        assert(rd32(m.bytes + 32) == 0 && rd32(m.bytes + 36) == 40);
        const uint8_t *limits = m.bytes + 40;
        assert(rd32(limits) == 0 && rd32(limits + 4) == IOSURFACE_ROW_ALIGN - 1);
        assert(rd64(limits + 8) == IOSURFACE_LIMIT_MAX_BYTES_PER_ROW);
        assert(rd64(limits + 16) == IOSURFACE_LIMIT_MAX_WIDTH);
        assert(rd64(limits + 24) == IOSURFACE_LIMIT_MAX_HEIGHT);
        assert(rd32(limits + 32) == 0x00010000 && rd32(limits + 36) == 0);
        assert(rd32(m.bytes + 80) == 0 && rd64(m.bytes + 84) == 0);
        metal_msg close = {0};
        metal_rpc(&close, conn, 2816, 24, 36);
        assert(rd32(close.bytes + 32) == 0);
        metal_release(conn);
    }
    /* IOServiceAddMatchingNotification: first drain lists current matches. */
    mach_port_name_t note = add_notification("IOServiceFirstMatch", "IOSurfaceRoot", 0);
    mach_port_name_t svc = metal_next(note);
    assert(svc == root && !metal_next(note));
    metal_release(svc);
    metal_release(note);
    note = add_notification("IOServiceMatched", "MissingGPU", 0);
    assert(!metal_next(note));
    metal_release(note);
    note = add_notification("IOServiceTerminate", "IOSurfaceRoot", 0);
    assert(!metal_next(note));
    metal_release(note);
    add_notification("IOServiceBogus", "IOSurfaceRoot", kIOReturnUnsupported);
    match_inband(2880, "IOProviderClass", "IOCoreSurfaceRoot", 0);
    match_inband(2880, "IONameMatch", "IOCoreSurfaceRootX", 0);
    assert_no_clients();
    assert(namespace_entries() == baseline);
}

static void test_client_lifetime(void) {
    mach_port_t task = ipc_task_self(), mailbox = 0;
    unsigned baseline = namespace_entries();
    metal_msg malformed = {0};
    unsigned malformed_size = metal_xml_request(&malformed, "MissingGPU");
    wr32(malformed.bytes + 36, 510); /* claimed count exceeds the supplied message */
    metal_rpc(&malformed, metal_master, 2804, malformed_size, 36);
    assert(rd32(malformed.bytes + 32) == kIOReturnBadArgument);
    mach_port_name_t held[IOKIT_MAX_ITERATORS];
    for (unsigned i = 0; i < IOKIT_MAX_ITERATORS; i++) {
        held[i] = metal_xml_match("MissingGPU");
        assert(held[i] && !metal_next(held[i]));
    }
    metal_msg full = {0};
    unsigned size = metal_xml_request(&full, "MissingGPU");
    metal_rpc(&full, metal_master, 2804, size, 36);
    assert(rd32(full.bytes + 32) == KERN_NO_SPACE); /* exhausted cursors are still live */
    for (unsigned i = 0; i < IOKIT_MAX_ITERATORS; i++) metal_release(held[i]);
    assert(!ipc_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &mailbox));
    for (int header = 0; header <= 1; header++) {
        for (int move = 0; move <= 1; move++) {
            mach_port_name_t iter = metal_match(2881, "IOSurfaceRoot", 1);
            mach_port_name_t alias = 0x71003;
            if (move) {
                mach_port_name_t copy = 0;
                int acquired = 0;
                assert(!ipc_port_extract_right(task, iter, MACH_MSG_TYPE_COPY_SEND, &copy, &acquired));
                assert(copy == iter && acquired == MACH_MSG_TYPE_PORT_SEND);
                assert(!ipc_port_insert_right(task, alias, copy, MACH_MSG_TYPE_MOVE_SEND));
            } else assert(!ipc_port_insert_right(task, alias, iter, MACH_MSG_TYPE_COPY_SEND));
            if (header) assert(!ipc_port_destroy(task, iter));
            else metal_release(iter);
            unsigned disp = move ? MACH_MSG_TYPE_MOVE_SEND : MACH_MSG_TYPE_COPY_SEND;
            metal_msg msg = {0};
            msg.h.msgh_remote_port = mailbox;
            msg.h.msgh_local_port = header ? alias : 0;
            msg.h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MAKE_SEND, header ? disp : 0);
            msg.h.msgh_size = header ? 24 : 40;
            if (!header) {
                msg.h.msgh_bits |= MACH_MSGH_BITS_COMPLEX;
                wr32(msg.bytes + 24, 1);
                wr32(msg.bytes + 28, alias);
                msg.bytes[38] = disp;
            }
            assert(!ipc_msg(&msg, MACH_SEND_MSG, msg.h.msgh_size, 0, 0, 0, 0, NULL, 0));
            if (!move) metal_release(alias);
            assert(!ipc_port_from_name(alias)); /* only the queued message owns this iterator */
            mach_port_name_t independent = metal_match(2881, "MissingGPU", 1);
            assert(!metal_next(independent));
            metal_release(independent);
            assert(!ipc_msg(&msg, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(msg), mailbox, 0, 0, NULL, 0));
            iter = header ? msg.h.msgh_remote_port : metal_port(&msg);
            assert(iter && metal_next(iter) == iosurface_root_port());
            metal_release(iosurface_root_port());
            assert(!metal_next(iter));
            metal_release(iter);
            assert_no_clients();
        }
    }

    /* A dropped regular message can contain multiple holds on the same
     * object. Drop both without ever installing a receiver-side name. */
    mach_port_name_t abandon = metal_match(2881, "MissingGPU", 1);
    metal_msg copies = {0};
    copies.h.msgh_bits = MACH_MSGH_BITS_COMPLEX | MACH_MSG_TYPE_MAKE_SEND;
    copies.h.msgh_remote_port = mailbox;
    copies.h.msgh_size = 52;
    wr32(copies.bytes + 24, 2);
    wr32(copies.bytes + 28, abandon);
    wr32(copies.bytes + 40, abandon);
    copies.bytes[38] = MACH_MSG_TYPE_COPY_SEND;
    copies.bytes[50] = MACH_MSG_TYPE_MOVE_SEND;
    assert(!ipc_msg(&copies, MACH_SEND_MSG, 52, 0, 0, 0, 0, NULL, 0));
    assert(!ipc_port_from_name(abandon));
    assert(ipc_msg(&copies, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, 24, mailbox, 0, 0, NULL, 0)
           == MACH_RCV_TOO_LARGE);
    assert_no_clients();

    /* Drop an unreceived MIG reply. Its new iterator never had a user. */
    metal_msg pending = {0};
    pending.h.msgh_size = metal_xml_request(&pending, "MissingGPU");
    pending.h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE);
    pending.h.msgh_remote_port = metal_master;
    pending.h.msgh_local_port = mailbox;
    pending.h.msgh_id = 2804;
    assert(!ipc_msg(&pending, MACH_SEND_MSG, pending.h.msgh_size, 0, 0, 0, 0, NULL, 0));
    assert(!ipc_port_destroy(task, mailbox));
    assert_no_clients();

    mach_port_name_t svc = iosurface_root_port();
    for (int i = 0; i < MAX_PORTS + 1; i++) {
        mach_port_name_t iter = metal_match(2881, "MissingGPU", 1);
        assert(iter && !metal_next(iter));
        metal_release(iter);
        mach_port_name_t conn = metal_connection(svc);
        assert(conn);
        if (i & 1) {
            assert(!ipc_port_mod_refs(task, conn, MACH_PORT_RIGHT_SEND, 1));
            metal_msg close = {0};
            metal_rpc(&close, conn, 2816, 24, 36);
            assert(!rd32(close.bytes + 32));
            metal_release(conn);
            mach_port_name_t replacement = metal_connection(svc);
            assert(replacement && replacement != conn);
            assert(iokit_connection_service(conn, NULL, NULL) == KERN_INVALID_NAME);
            metal_release(replacement);
        }
        metal_release(conn); /* closing is not required to reclaim an unused client */
    }
    assert_no_clients();
    assert(namespace_entries() == baseline);
}

static void metal_discovery(const char *setting, const char *stem) {
    if (setting) assert(!setenv("IOSWINE_METAL_PLUGIN", setting, 1));
    else assert(!unsetenv("IOSWINE_METAL_PLUGIN"));
    assert(iosurface_init() == KERN_SUCCESS && iokit_init() == KERN_SUCCESS);
    mach_port_name_t svc = iokit_lookup_service_port("IOAcceleratorES");
    assert(!ipc_port_allocate(ipc_task_self(), MACH_PORT_RIGHT_RECEIVE, &metal_reply_port));
    metal_master = iokit_master_port();
    metal_msg version = {0};
    metal_rpc(&version, metal_master, 2877, 24, 44);
    assert(!rd32(version.bytes + 32) && rd64(version.bytes + 36) > 0x1335184);
    test_iosurface_discovery();
    mach_port_name_t xml_iter = metal_xml_match("IOAcceleratorES");
    assert(xml_iter && metal_next(xml_iter) == svc);
    if (svc) metal_release(svc);
    metal_release(xml_iter);
    if (!stem) {
        mach_port_name_t iter = metal_match(2881, "IOAcceleratorES", 1);
        assert(!svc && iter && !metal_next(iter));
        metal_release(iter);
        if (!setting) test_client_lifetime();
        metal_release(metal_master);
        return;
    }
    assert(svc);
    metal_match(2880, "AGXAccelerator", 0);
    mach_port_name_t iter = metal_match(2881, "IOAcceleratorES", 1);
    assert(iter && metal_next(iter) == svc && !metal_next(iter));
    metal_release(iter);
    uint64_t id = metal_entry_id(svc);
    assert(id && id != metal_entry_id(iosurface_root_port()));
    assert(metal_match(2880, "IOAcceleratorES", 1) == svc && id == metal_entry_id(svc));
    metal_release(svc);
    uint32_t n = metal_properties(svc, "MetalPluginName", 2048, 0);
    assert(rd32(property_output + 4) == (0x89000000u | strlen(stem)));
    assert(n >= 8 + strlen(stem) && !memcmp(property_output + 8, stem, strlen(stem)));
    metal_properties(svc, "MetalPluginClassName", 2048, kIOReturnNotFound);
    metal_properties(svc, "MetalPluginName", 1, KERN_NO_SPACE);
    n = metal_properties(svc, NULL, 2048, 0);
    osser_value *dict = NULL;
    assert(rd32(property_output + 8) == 0x08000008 && !memcmp(property_output + 12, "IOClass", 8));
    assert(pool_decode(property_output, n, &dict) == 0 && dict->count == 2);
    assert(dict_str_eq(dict, "IOClass", "IOAcceleratorES") && dict_str_eq(dict, "MetalPluginName", stem));

    mach_port_name_t conn = metal_connection(svc), owner = 0;
    assert(conn);
    assert(!iokit_connection_service(conn, NULL, &owner) && owner == svc);
    assert(surface_trap(conn, 2, 1, 0, NULL) == kIOReturnUnsupported);
    metal_msg close = {0};
    metal_rpc(&close, conn, 2816, 24, 36);
    assert(!rd32(close.bytes + 32) && iokit_connection_service(conn, NULL, NULL) == KERN_INVALID_NAME);
    assert(surface_trap(conn, 3, 1, 0, NULL) == KERN_INVALID_NAME);
    metal_release(conn);
    metal_release(svc);
    assert(metal_match(2880, "IOAcceleratorES", 1) == svc && metal_entry_id(svc) == id);
    metal_release(svc);
    metal_release(metal_master);
    assert(iokit_master_port() == metal_master);
    if (!strcmp(setting, "1")) test_client_lifetime();
    metal_release(metal_master);
}

static void gles_discovery(const char *metal_setting, const char *gles_setting,
                           const char *want_metal, const char *want_gles) {
    if (metal_setting) assert(!setenv("IOSWINE_METAL_PLUGIN", metal_setting, 1));
    else assert(!unsetenv("IOSWINE_METAL_PLUGIN"));
    if (gles_setting) assert(!setenv("IOSWINE_GLES_PLUGIN", gles_setting, 1));
    else assert(!unsetenv("IOSWINE_GLES_PLUGIN"));
    assert(iosurface_init() == KERN_SUCCESS && iokit_init() == KERN_SUCCESS);
    mach_port_name_t svc = iokit_lookup_service_port("IOAcceleratorES");
    assert(!ipc_port_allocate(ipc_task_self(), MACH_PORT_RIGHT_RECEIVE, &metal_reply_port));
    metal_master = iokit_master_port();
    if (!want_metal && !want_gles) {
        assert(!svc);
        mach_port_name_t iter = metal_match(2881, "IOAcceleratorES", 1);
        assert(iter && !metal_next(iter));
        metal_release(iter);
        metal_release(metal_master);
        return;
    }
    assert(svc);
    if (want_gles) {
        uint32_t n = metal_properties(svc, "IOGLESBundleName", 2048, 0);
        assert(rd32(property_output + 4) == (0x89000000u | strlen(want_gles)));
        assert(n >= 8 + strlen(want_gles) && !memcmp(property_output + 8, want_gles, strlen(want_gles)));
    } else {
        metal_properties(svc, "IOGLESBundleName", 2048, kIOReturnNotFound);
    }
    if (want_metal) {
        uint32_t n = metal_properties(svc, "MetalPluginName", 2048, 0);
        assert(rd32(property_output + 4) == (0x89000000u | strlen(want_metal)));
        assert(n >= 8 + strlen(want_metal) && !memcmp(property_output + 8, want_metal, strlen(want_metal)));
    } else {
        metal_properties(svc, "MetalPluginName", 2048, kIOReturnNotFound);
    }
    metal_properties(svc, "IOGLESMetalBundleName", 2048, kIOReturnNotFound);
    uint32_t n = metal_properties(svc, NULL, 2048, 0);
    osser_value *dict = NULL;
    uint32_t want_cnt = 1u + (want_metal ? 1u : 0u) + (want_gles ? 1u : 0u);
    assert(pool_decode(property_output, n, &dict) == 0 && dict->count == want_cnt);
    assert(dict_str_eq(dict, "IOClass", "IOAcceleratorES"));
    if (want_metal) assert(dict_str_eq(dict, "MetalPluginName", want_metal));
    if (want_gles) assert(dict_str_eq(dict, "IOGLESBundleName", want_gles));
    metal_release(metal_master);
}

static void test_gles_mode(const char *metal_setting, const char *gles_setting,
                           const char *want_metal, const char *want_gles) {
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) { gles_discovery(metal_setting, gles_setting, want_metal, want_gles); _exit(0); }
    int status;
    assert(waitpid(pid, &status, 0) == pid);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

static void test_metal_mode(const char *setting, const char *stem) {
    /* Each process gets a fresh startup registry, including once-only gates. */
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) { unsetenv("IOSWINE_GLES_PLUGIN"); metal_discovery(setting, stem); _exit(0); }
    int status;
    assert(waitpid(pid, &status, 0) == pid);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

/* WebContent has no Metal plugin. QuartzCore's CAMetalContextCreate polls
 * for IOAcceleratorES for 30 s while none exists, so a content child gets a
 * bare service: it matches, but carries no plugin name for Metal or GLES. */
static void webkit_accelerator_discovery(const char *role, const char *fd, const char *metal, int want_bare) {
    unsetenv("IOSWINE_GLES_PLUGIN");
    if (metal) assert(!setenv("IOSWINE_METAL_PLUGIN", metal, 1));
    else assert(!unsetenv("IOSWINE_METAL_PLUGIN"));
    if (role) assert(!setenv("IOSWINE_WEBKIT_ROLE", role, 1));
    if (fd) assert(!setenv("IOSWINE_WEBKIT_CHILD_FD", fd, 1));
    assert(iosurface_init() == KERN_SUCCESS && iokit_init() == KERN_SUCCESS);
    mach_port_name_t svc = iokit_lookup_service_port("IOAcceleratorES");
    assert(!ipc_port_allocate(ipc_task_self(), MACH_PORT_RIGHT_RECEIVE, &metal_reply_port));
    metal_master = iokit_master_port();
    mach_port_name_t iter = metal_match(2881, "IOAcceleratorES", 1);
    if (!metal && !want_bare) {
        assert(!svc && iter && !metal_next(iter));
        metal_release(iter);
        metal_release(metal_master);
        return;
    }
    assert(svc && iter && metal_next(iter) == svc && !metal_next(iter));
    metal_release(svc);
    metal_release(iter);
    if (metal) {
        uint32_t n = metal_properties(svc, "MetalPluginName", 2048, 0);
        assert(n >= 8 + strlen("IOSwineMetal") && !memcmp(property_output + 8, "IOSwineMetal", 12));
    } else {
        metal_properties(svc, "MetalPluginName", 2048, kIOReturnNotFound);
        metal_properties(svc, "IOGLESBundleName", 2048, kIOReturnNotFound);
        uint32_t n = metal_properties(svc, NULL, 2048, 0);
        osser_value *dict = NULL;
        assert(pool_decode(property_output, n, &dict) == 0 && dict->count == 1);
        assert(dict_str_eq(dict, "IOClass", "IOAcceleratorES"));
    }
    metal_release(metal_master);
}

static void test_webkit_accelerator(const char *role, const char *fd, const char *metal, int want_bare) {
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) { webkit_accelerator_discovery(role, fd, metal, want_bare); _exit(0); }
    int status;
    assert(waitpid(pid, &status, 0) == pid);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

static void write_sysfs_file(const char *dir, const char *leaf, const char *val) {
    char p[256];
    FILE *f;
    snprintf(p, sizeof(p), "%s/%s", dir, leaf);
    f = fopen(p, "wb");
    assert(f != NULL);
    assert(fwrite(val, 1, strlen(val), f) == strlen(val));
    assert(fclose(f) == 0);
}

static uint32_t metal_property_plane(mach_port_name_t service, const char *plane,
                                     const char *key, uint32_t options,
                                     uint64_t capacity, uint32_t expected_error) {
    metal_msg m = {0};
    uint32_t pos = 32;
    unsigned pcount = (unsigned)strlen(plane) + 1;
    unsigned kcount = (unsigned)strlen(key) + 1;
    wr32(m.bytes + pos + 4, pcount);
    memcpy(m.bytes + pos + 8, plane, pcount);
    pos += 8 + ((pcount + 3) & ~3u);
    wr32(m.bytes + pos + 4, kcount);
    memcpy(m.bytes + pos + 8, key, kcount);
    pos += 8 + ((kcount + 3) & ~3u);
    wr32(m.bytes + pos, options);
    pos += 4;
    wr64(m.bytes + pos, (uintptr_t)property_output);
    wr64(m.bytes + pos + 8, capacity);
    memset(property_output, 0xcc, sizeof(property_output));
    metal_rpc(&m, service, 2889, pos + 16, expected_error ? 36 : 64);
    if (expected_error) {
        assert(rd32(m.bytes + 32) == expected_error && property_output[0] == 0xcc);
        return 0;
    }
    uint64_t len = rd64(m.bytes + 52);
    assert(len <= capacity && len >= 8 && rd32(property_output) == OSSER_SIGNATURE);
    return (uint32_t)len;
}

static void power_source_discovery(const char *dir) {
    setenv("IOSWINE_POWER_SUPPLY_DIR", dir, 1);
    unsetenv("IOSWINE_METAL_PLUGIN");
    unsetenv("IOSWINE_GLES_PLUGIN");
    ipc_init();
    assert(iokit_init() == KERN_SUCCESS);
    metal_master = iokit_master_port();
    metal_reply_port = ipc_mach_reply_port();
    assert(metal_master && metal_reply_port);

    mach_port_name_t svc = metal_match(2880, "IOPMPowerSource", 1);
    assert(svc != MACH_PORT_NULL);
    mach_port_name_t alias = metal_match(2880, "AppleSmartBattery", 1);
    assert(alias == svc);

    /* -[UIDevice setBatteryMonitoringEnabled:] (23G90 0x189464384): first-match
     * notification on IOPMPowerSource, drain it, arm IOGeneralInterest on the
     * battery, then read its properties. */
    mach_port_name_t note = add_notification("IOServiceFirstMatch", "IOPMPowerSource", 0);
    mach_port_name_t battery = metal_next(note);
    assert(battery == svc && !metal_next(note));
    mach_port_name_t interest = add_interest(battery, "IOGeneralInterest", 0);
    assert(interest != MACH_PORT_NULL && !metal_next(interest));
    metal_release(interest);
    add_interest(battery, "IOSomethingElse", kIOReturnUnsupported);
    add_interest(note, "IOGeneralInterest", kIOReturnBadArgument); /* an iterator is not a service */
    metal_release(battery);
    metal_release(note);

    /* Query full property dict via 2888. */
    uint32_t n = metal_properties(svc, NULL, 2048, 0);
    osser_value *dict = NULL;
    const osser_value *v = NULL;
    uint64_t u = 0;
    int b = 0;
    assert(pool_decode(property_output, n, &dict) == 0);
    assert(dict_str_eq(dict, "IOClass", "IOPMPowerSource"));
    assert(osser_dict_find(dict, "CurrentCapacity", &v) == 0 && osser_as_uint64(v, &u) == 0 && u == 83);
    assert(osser_dict_find(dict, "MaxCapacity", &v) == 0 && osser_as_uint64(v, &u) == 0 && u == 100);
    assert(osser_dict_find(dict, "IsCharging", &v) == 0 && osser_as_bool(v, &b) == 0 && b == 1);
    assert(osser_dict_find(dict, "ExternalConnected", &v) == 0 && osser_as_bool(v, &b) == 0 && b == 1);
    assert(osser_dict_find(dict, "FullyCharged", &v) == 0 && osser_as_bool(v, &b) == 0 && b == 0);
    assert(osser_dict_find(dict, "BatteryInstalled", &v) == 0 && osser_as_bool(v, &b) == 0 && b == 1);
    assert(osser_dict_find(dict, "ExternalChargeCapable", &v) == 0 && osser_as_bool(v, &b) == 0 && b == 1);
    assert(osser_dict_find(dict, "AtCriticalLevel", &v) == 0 && osser_as_bool(v, &b) == 0 && b == 0);
    assert(osser_dict_find(dict, "Voltage", &v) == 0 && osser_as_uint64(v, &u) == 0 && u == 4150);
    assert(osser_dict_find(dict, "Temperature", &v) == 0 && osser_as_uint64(v, &u) == 0 && u == 2950);

    /* Query single property via 2889 with IOService plane + recursive option. */
    n = metal_property_plane(svc, "IOService", "CurrentCapacity", 1, 2048, 0);
    assert(pool_decode(property_output, n, &dict) == 0 && osser_as_uint64(dict, &u) == 0 && u == 83);

    /* Invalid plane or invalid option bits still rejected. */
    metal_property_plane(svc, "BadPlane", "CurrentCapacity", 0, 2048, kIOReturnBadArgument);
    metal_property_plane(svc, "IOService", "CurrentCapacity", 0x80, 2048, kIOReturnBadArgument);

    /* Live refresh: update sysfs files and verify updated capacity/status. */
    write_sysfs_file(dir, "capacity", "100\n");
    write_sysfs_file(dir, "status", "Full\n");
    n = metal_properties(svc, NULL, 2048, 0);
    assert(pool_decode(property_output, n, &dict) == 0);
    assert(osser_dict_find(dict, "CurrentCapacity", &v) == 0 && osser_as_uint64(v, &u) == 0 && u == 100);
    assert(osser_dict_find(dict, "IsCharging", &v) == 0 && osser_as_bool(v, &b) == 0 && b == 0);
    assert(osser_dict_find(dict, "FullyCharged", &v) == 0 && osser_as_bool(v, &b) == 0 && b == 1);

    metal_release(metal_master);
}

static void test_power_source_and_plane_search(void) {
    char tmpl[] = "/tmp/iokit_ps_XXXXXX";
    char *dir = mkdtemp(tmpl);
    CHECK(dir != NULL);
    if (!dir) return;
    write_sysfs_file(dir, "capacity", "83\n");
    write_sysfs_file(dir, "status", "Charging\n");
    write_sysfs_file(dir, "voltage_now", "4150000\n");
    write_sysfs_file(dir, "temp", "295\n");
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) { power_source_discovery(dir); _exit(0); }
    int status = 0;
    assert(waitpid(pid, &status, 0) == pid);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    char p[256];
    snprintf(p, sizeof(p), "%s/capacity", dir); unlink(p);
    snprintf(p, sizeof(p), "%s/status", dir); unlink(p);
    snprintf(p, sizeof(p), "%s/voltage_now", dir); unlink(p);
    snprintf(p, sizeof(p), "%s/temp", dir); unlink(p);
    rmdir(dir);
}

int main(int argc, char **argv) {
    uint32_t iterations = 10000;
    int rc;
    if (argc > 1) {
        iterations = (uint32_t)atoi(argv[1]);
        if (iterations == 0) iterations = 10000;
    }
    printf("iokit_test: IOKit + IOSurface host test\n");
    printf("23G90 registry: IOSurface name/open/limits, XML/binary, plugin off/on, 2049 lifetime cycles per mode ... ");
    fflush(stdout);
    SCEN_BEGIN();
    test_metal_mode(NULL, NULL);
    test_metal_mode("0", NULL);
    test_metal_mode("", NULL);
    test_metal_mode("../Elsewhere", NULL);
    test_metal_mode("1", "IOSwineMetal");
    test_metal_mode("Test-Metal.v2", "Test-Metal.v2");
    test_gles_mode(NULL, NULL, NULL, NULL);
    test_gles_mode(NULL, "0", NULL, NULL);
    test_gles_mode(NULL, "", NULL, NULL);
    test_gles_mode(NULL, "../Elsewhere", NULL, NULL);
    test_gles_mode(NULL, "1", NULL, "IOSwineGLEngine");
    test_gles_mode(NULL, "Custom-GL.v1", NULL, "Custom-GL.v1");
    test_gles_mode("1", "1", "IOSwineMetal", "IOSwineGLEngine");
    test_webkit_accelerator("content", "3", NULL, 1);
    test_webkit_accelerator("network", "3", NULL, 0);
    test_webkit_accelerator("content", NULL, NULL, 0);
    test_webkit_accelerator(NULL, NULL, NULL, 0);
    test_webkit_accelerator("content", "3", "1", 0);
    test_power_source_and_plane_search();
    SCEN_END();
    unsetenv("IOSWINE_METAL_PLUGIN");
    unsetenv("IOSWINE_GLES_PLUGIN");
    rc = iosurface_init();
    CHECK(rc == KERN_SUCCESS);
    if (rc != KERN_SUCCESS) {
        printf("iosurface_init failed: %d\n", rc);
        printf("TOTAL: %d checks, %d failures\n", g_checks,
               g_failures);
        return 1;
    }
    scen_1_osser();
    scen_2_mig_registry();
    test_surface_events();
    test_native_surface();
    test_native_planes();
    scen_3_surface_create_map_lock();
    scen_4_values_use_release();
    scen_5_errors();
    scen_6_fuzz(iterations);
    printf("TOTAL: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
