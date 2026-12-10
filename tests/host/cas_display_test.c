/* 23G90 _CASGetDisplays, through bootstrap lookup and real Mach queues. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "bks.h"
#include "bplist.h"
#include "launchd.h"

/* Only receiver VM allocation and unrelated services are substituted. */
static int active, carender, force_local, fail_alloc, allocations;
static const char *screen_spec;
const char *lsk_getenv(const char *name) {
    if (!strcmp(name, "IOSWINE_SCREEN")) return screen_spec;
    if (!strcmp(name, "IOSWINE_CARENDER")) return carender ? "1" : NULL;
    if (!strcmp(name, "CA_FORCE_LOCAL_SERVER")) return force_local ? "0" : NULL;
    if (!strcmp(name, "IOSWINE_RENDERS_LOCALLY") || !strcmp(name, "IOSWINE_SNAPSHOT") ||
        !strcmp(name, "IOSWINE_FAKEBOARD")) return active ? "1" : NULL;
    return NULL;
}
int _mach_vm_allocate(uint32_t task, uint64_t *p, uint64_t n, int flags) {
    assert(task == 0x103 && n == 42 && flags == 1);
    if (fail_alloc) return KERN_NO_SPACE;
    *p = (uintptr_t)malloc(n);
    assert(*p);
    allocations++;
    return KERN_SUCCESS;
}
int _mach_vm_deallocate(uint32_t task, uint64_t p, uint64_t n) {
    assert(task == 0x103 && n == 42 && p && allocations > 0);
    free((void *)(uintptr_t)p);
    allocations--;
    return KERN_SUCCESS;
}
uint64_t _mach_absolute_time(void) { static uint64_t t; return ++t; }
int _mach_timebase_info(uint32_t *p) { p[0] = p[1] = 1; return 0; }
int hidsys_is_enabled(void) { return 0; }
void fakeboard_note_w00t(uint32_t service, uint32_t ep) { (void)service; (void)ep; abort(); }
int fakeboard_next_callout(uint8_t *b, uint32_t cap, uint32_t *n, uint32_t *id) {
    (void)b; (void)cap; (void)n; (void)id; return 0;
}
void snapshot_init(void) {}
void carender_init(void) {}
#define UNUSED_SERVICE(fn) int fn(const mach_msg_header_t *h, uint32_t n, uint8_t *p, \
                                  uint32_t cap, uint32_t *size) { \
    (void)h; (void)n; (void)p; (void)cap; (void)size; abort(); }
UNUSED_SERVICE(iokit_process_msg)
UNUSED_SERVICE(hidsys_process_msg)
UNUSED_SERVICE(svchost_process_msg)
UNUSED_SERVICE(notifyd_process_msg)

typedef union { mach_msg_header_t h; uint32_t words[64]; uint8_t bytes[256]; } message;
static mach_port_name_t reply_port;

static mach_port_name_t lookup(const char *name, int expected_error) {
    uint8_t dict[128];
    xw_builder b;
    assert(!xw_builder_init(&b, dict, sizeof(dict)) && !xw_dict_begin(&b));
    assert(!xw_dict_add_string(&b, "name", name) && !xw_dict_end(&b));
    message m = {.h = {.msgh_bits = 0x1513, .msgh_remote_port = 0x203,
                       .msgh_local_port = reply_port, .msgh_id = 0x100000cf}};
    m.h.msgh_size = sizeof(m.h) + xw_builder_len(&b);
    memcpy(m.bytes + sizeof(m.h), dict, xw_builder_len(&b));
    assert(ipc_msg(&m, MACH_SEND_MSG | MACH_RCV_MSG | MACH_RCV_TIMEOUT,
                   m.h.msgh_size, sizeof(m), reply_port, 0, 0, NULL, 0) == MACH_MSG_SUCCESS);
    xw_envelope env;
    xw_reader reader;
    xw_value v;
    int64_t error;
    assert(!xw_envelope_parse(m.bytes, m.h.msgh_size, &env));
    assert(!xw_reader_init(&reader, env.payload, env.payload_len, env.descs, env.ndescs));
    assert(!xw_dict_find(&reader, "error", &v) && !xw_as_int64(&v, &error));
    assert(error == expected_error);
    if (error) { assert(env.ndescs == 0); return 0; }
    assert(env.ndescs == 1 && env.descs[0].disposition == MACH_MSG_TYPE_PORT_SEND);
    assert(!xw_dict_find(&reader, "port", &v) && v.type == XW_TYPE_MACH_SEND && v.desc == 0);
    return (mach_port_name_t)env.descs[0].obj;
}

static message request(mach_port_name_t dest) {
    /* Stub stack at 0x183f7fa7c. msgh_size is unset; send_size is 36. */
    message m = {.words = {0x1513, 0, dest, reply_port, 0, 40231, 0, 1, 0}};
    return m;
}

static void send_query(message *m, uint32_t n) {
    assert(ipc_msg(m, MACH_SEND_MSG, n, 0, 0, 0, 0, NULL, 0) == MACH_MSG_SUCCESS);
}

static int receive(message *m, uint32_t n, uint32_t options) {
    return ipc_msg(m, MACH_RCV_MSG | MACH_RCV_TIMEOUT | options, 0, n, reply_port, 0, 0, NULL, 0);
}

static uint64_t check_list(message *m) {
    uint64_t address;
    memcpy(&address, m->bytes + 28, 8);
    assert(address);
    /* Golden received header, body, OOL descriptor, NDR, byte count, trailer. */
    message expected = {.words = {0x80001200, 56, 0, reply_port, 0, 40331, 1,
                                 0, 0, 0x01000101, 42, 0, 1, 42, 0, 8}};
    memcpy(expected.bytes + 28, &address, 8);
    assert(!memcmp(m->bytes, expected.bytes, 64));
    bp_value storage[4], *root = NULL;
    bp_arena arena;
    bp_arena_init(&arena, (uint8_t *)storage, sizeof(storage));
    assert(bp_parse((const uint8_t *)(uintptr_t)address, 42, &arena, &root) == XW_OK);
    assert(root && root->type == BP_ARRAY && !root->child);
    return address;
}

static void check_error(message m, uint32_t send_size, int retcode) {
    uint32_t rid = (uint32_t)m.h.msgh_id + 100u;
    send_query(&m, send_size);
    assert(receive(&m, 44, 0) == MACH_MSG_SUCCESS);
    assert(!(m.h.msgh_bits & MACH_MSGH_BITS_COMPLEX) && m.h.msgh_size == 36);
    assert(!m.h.msgh_remote_port && m.h.msgh_local_port == reply_port && (uint32_t)m.h.msgh_id == rid);
    uint32_t body[] = {0, 1, (uint32_t)retcode, 0, 8};
    assert(!memcmp(m.bytes + 24, body, sizeof(body)));
}

int main(void) {
    ipc_init();
    reply_port = ipc_mach_reply_port();
    assert(reply_port);
    lookup(CAS_DISPLAY_SERVICE, 124);
    active = carender = 1;
    lookup(CAS_DISPLAY_SERVICE, 124);
    carender = 0; force_local = 1;
    lookup(CAS_DISPLAY_SERVICE, 124);
    force_local = 0;
    mach_port_name_t cas = lookup(CAS_DISPLAY_SERVICE, 0);
    assert(cas && cas == lookup(CAS_DISPLAY_SERVICE, 0));
    lookup("com.apple.CARenderServer.other", 124);
    mach_port_name_t bks = lookup("com.apple.backboard.display.services", 0);
    assert(bks && bks != cas);
    check_error(request(bks), 36, -301);
    mach_port_name_t ordinary = ipc_mach_reply_port();
    assert(ordinary && ipc_port_insert_right(0, ordinary, ordinary, MACH_MSG_TYPE_MAKE_SEND) == KERN_SUCCESS);
    message local = request(ordinary);
    send_query(&local, 36);
    assert(ipc_msg(&local, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(local), ordinary,
                   0, 0, NULL, 0) == MACH_MSG_SUCCESS && local.h.msgh_id == 40231);
    screen_spec = "1000x1875@2.5";
    message m = request(bks);
    m.h.msgh_id = BKS_DISPLAY_MIG_GET_MAIN_SCREEN_INFO;
    send_query(&m, 24);
    assert(receive(&m, 68, 0) == MACH_MSG_SUCCESS && m.h.msgh_size == 60 && m.h.msgh_id == 6001112);
    float geometry[4];
    memcpy(geometry, m.bytes + 36, sizeof(geometry));
    assert(geometry[0] == 1000 && geometry[1] == 1875 && geometry[2] == 2.5f && geometry[3] == 0);

    m = request(cas);
    send_query(&m, 36);
    send_query(&m, 36);
    assert(!allocations && receive(&m, 63, MACH_RCV_LARGE) == MACH_RCV_TOO_LARGE);
    assert(!allocations && receive(&m, 64, 0) == MACH_MSG_SUCCESS);
    uint64_t a = check_list(&m);
    ((uint8_t *)(uintptr_t)a)[0] = '!'; /* second reply must not share this VM */
    assert(receive(&m, 64, 0) == MACH_MSG_SUCCESS);
    uint64_t b = check_list(&m);
    assert(a != b && allocations == 2);
    _mach_vm_deallocate(0x103, a, 42);
    _mach_vm_deallocate(0x103, b, 42);

    m = request(cas);
    send_query(&m, 36);
    assert(receive(&m, 63, 0) == MACH_RCV_TOO_LARGE && !allocations);
    m = request(cas);
    m.h.msgh_local_port = ipc_mach_reply_port();
    assert(m.h.msgh_local_port && m.h.msgh_local_port != reply_port);
    send_query(&m, 36);
    assert(ipc_port_destroy(0, m.h.msgh_local_port) == KERN_SUCCESS && !allocations);
    m = request(cas);
    send_query(&m, 36);
    fail_alloc = 1;
    assert(receive(&m, 64, 0) == MACH_RCV_BODY_ERROR && !allocations);
    fail_alloc = 0;
    check_error(request(cas), 32, -304);
    m = request(cas); m.h.msgh_bits |= MACH_MSGH_BITS_COMPLEX;
    check_error(m, 36, -304);
    m = request(cas); m.words[8] = 1;
    check_error(m, 36, KERN_FAILURE);
    m = request(cas); m.h.msgh_id = BKS_DISPLAY_MIG_GET_MAIN_SCREEN_INFO;
    check_error(m, 36, -301);

    assert(ipc_port_destroy(0, cas) == KERN_SUCCESS);
    cas = lookup(CAS_DISPLAY_SERVICE, 0); /* dropping a send name cannot destroy the server */
    m = request(cas);
    assert(ipc_msg(&m, MACH_SEND_MSG | MACH_RCV_MSG | MACH_RCV_TIMEOUT, 36, 64,
                   reply_port, 0, 0, NULL, 0) == MACH_MSG_SUCCESS);
    _mach_vm_deallocate(0x103, check_list(&m), 42);
    assert(!allocations);
    puts("cas_display_test: PASS");
    return 0;
}
