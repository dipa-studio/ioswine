/* WebKit tile paint path across two real processes: WebContent allocates
 * 512x512 BGRA tile IOSurfaces, paints them amber/blue, exports them with
 * IOSurfaceCreateMachPort and sends them (plus a SharedMemory entry, as
 * RemoteLayerTreeTransaction does) in one complex RemoteLayerTreeDrawingAreaProxy_CommitLayerTree
 * message over the webkit relay. The UI process looks them up from the port
 * and must read back byte-identical pixels from the same shared backing. */
#define _GNU_SOURCE
#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "iosurface.h"
#include "linux.h"

#define MACH_HOST_TEST 1
#ifndef SYS_geteuid
#define SYS_geteuid 175
#endif
#ifndef SYS_getgid
#define SYS_getgid 176
#endif
#ifndef SYS_getegid
#define SYS_getegid 177
#endif
uint32_t *iosw_ref_mach_task_self_;
uintptr_t mach_host_tsd(void) { return 0; }
#include "thread_suspend.h"
int lsk_thread_names(struct lsk_thread_name names[LSK_MAX_THREAD_RECS], uint32_t *count) { (void)names; *count = 0; return 0; }
int lsk_thread_names_valid(const struct lsk_thread_name *names, uint32_t count) { (void)names; (void)count; return 1; }
#include "mach.c"

void set_errno(int err) { errno = err; }
int linux_to_darwin_errno(long linux_err) { return linux_err < 0 ? (int)(-linux_err) : 0; }
#define __asm__(x)
#include "vm.c"
#undef __asm__

enum { HELLO = 1000, PONG, PAINT2, QUIT, COMMIT_LAYER_TREE = 1815, TILE = 512, ROWBYTES = TILE * 4 };
enum { RULE_BYTES = 713504 };
typedef union { mach_msg_header_t h; uint8_t bytes[4096]; uint32_t words[1024]; } message;
static mach_port_t task, surface_conn;

static message header(unsigned id, mach_port_t dest, unsigned disp, mach_port_t reply, unsigned rdisp) {
    return (message){.h = {.msgh_bits = MACH_MSGH_BITS(disp, rdisp), .msgh_size = sizeof(mach_msg_header_t),
        .msgh_remote_port = dest, .msgh_local_port = reply, .msgh_id = id}};
}
static void add_port(message *m, mach_port_t name, unsigned disp) {
    mach_msg_port_descriptor_t d = {.name = name, .disposition = disp, .type = MACH_MSG_PORT_DESCRIPTOR};
    if (!(m->h.msgh_bits & MACH_MSGH_BITS_COMPLEX)) {
        m->h.msgh_bits |= MACH_MSGH_BITS_COMPLEX;
        m->h.msgh_size += 4;
    }
    ++m->words[6];
    memcpy(m->bytes + m->h.msgh_size, &d, sizeof(d));
    m->h.msgh_size += sizeof(d);
}
static void send_message(message *m) {
    assert(!ipc_msg(m, MACH_SEND_MSG, m->h.msgh_size, 0, 0, 0, 0, NULL, 0));
}
static message receive(mach_port_t dest, unsigned expected, pid_t peer_pid) {
    message m = {0};
    assert(!ipc_msg(&m, MACH_RCV_MSG | MACH_RCV_TIMEOUT | (3u << 24), 0, sizeof(m), dest, 5000, 0, NULL, 0));
    assert(m.h.msgh_id == expected);
    unsigned t = ((m.h.msgh_size + 3) & ~3u) / 4;
    assert(m.words[t + 1] == 52 && m.words[t + 10] == (unsigned)peer_pid);
    return m;
}
static mach_port_t new_receive(void) {
    mach_port_t p;
    assert(!ipc_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &p));
    return p;
}
static void want_type(mach_port_t name, int expected) {
    int type = 0;
    assert(!ipc_port_type(task, name, &type) && expected == type);
}
static mach_port_t body_port(const message *m, unsigned index) {
    mach_msg_port_descriptor_t d;
    assert((m->h.msgh_bits & MACH_MSGH_BITS_COMPLEX) && m->words[6] > index);
    memcpy(&d, m->bytes + 28 + index * sizeof(d), sizeof(d));
    assert(d.type == MACH_MSG_PORT_DESCRIPTOR && d.disposition == MACH_MSG_TYPE_PORT_SEND && d.name);
    return d.name;
}
static void open_surface_root(void) {
    assert(!iosurface_init());
    message m = header(2862, iosurface_root_port(), MACH_MSG_TYPE_COPY_SEND, new_receive(), MACH_MSG_TYPE_MAKE_SEND_ONCE);
    m.h.msgh_bits |= MACH_MSGH_BITS_COMPLEX;
    m.words[6] = 2;
    m.words[7] = task;
    m.bytes[38] = MACH_MSG_TYPE_COPY_SEND;
    m.bytes[51] = MACH_MSG_OOL_DESCRIPTOR;
    m.bytes[60] = m.bytes[72] = 1;
    assert(!ipc_msg(&m, MACH_SEND_MSG | MACH_RCV_MSG, 80, sizeof(m), m.h.msgh_local_port, 0, 0, NULL, 0));
    assert(!m.words[12]);
    surface_conn = body_port(&m, 0);
}
static void surface_call(iokit_method_call *c) {
    ipc_lock();
    iosurface_connect_method(surface_conn, c);
    ipc_unlock();
    assert(!c->retcode);
}
static uint64_t get64(const void *p) { uint64_t n; memcpy(&n, p, 8); return n; }
static uint32_t get32(const void *p) { uint32_t n; memcpy(&n, p, 4); return n; }

static const uint8_t AMBER[4] = {0x0b, 0x9e, 0xf5, 0xff}; /* #F59E0B as BGRA */
static const uint8_t BLUE[4] = {0xeb, 0x63, 0x25, 0xff};  /* #2563EB as BGRA */
static const uint8_t GREEN[4] = {0x5e, 0xc5, 0x22, 0xff}; /* #22C55E repaint */

static void fill(uint8_t *base, const uint8_t px[4]) {
    for (unsigned y = 0; y < TILE; ++y)
        for (unsigned x = 0; x < TILE; ++x) memcpy(base + y * ROWBYTES + x * 4, px, 4);
}
static void expect(const uint8_t *base, const uint8_t px[4]) {
    for (unsigned y = 0; y < TILE; ++y)
        for (unsigned x = 0; x < TILE; ++x) assert(!memcmp(base + y * ROWBYTES + x * 4, px, 4));
}

static unsigned create_tile(uint8_t **pixels) {
    static const char xml[] = "<dict><key>Width</key><integer>512</integer><key>Height</key><integer>512</integer>"
        "<key>PixelFormat</key><integer>1111970369</integer><key>BytesPerElement</key><integer>4</integer>"
        "<key>BytesPerRow</key><integer>2048</integer></dict>";
    uint8_t result[IOSURFACE_RESULT_SIZE_23G90];
    iokit_method_call c = {.selector = IOSURFACE_SEL_CREATE, .scalar_in_cnt = 1, .struct_in = (const void *)xml,
        .struct_in_len = sizeof(xml) - 1, .struct_out = result, .struct_out_cap = sizeof(result)};
    surface_call(&c);
    assert(get64(result + 0x28) == TILE && get64(result + 0x30) == TILE);
    *pixels = (uint8_t *)(uintptr_t)get64(result);
    return get32(result + 0x18);
}
static mach_port_t surface_port(unsigned id) {
    iokit_method_call c = {.selector = IOSURFACE_SEL_CREATE_PORT, .scalar_in = {id}, .scalar_in_cnt = 1, .scalar_out_cap = 1};
    surface_call(&c);
    return (mach_port_t)c.scalar_out[0];
}
static void lock_surface(unsigned id, int unlock) {
    ipc_lock();
    assert(!iosurface_trap_locked(unlock ? IOSURFACE_TRAP_UNLOCK : IOSURFACE_TRAP_LOCK, id, IOSURFACE_LOCK_READONLY, NULL));
    ipc_unlock();
}

/* Create after fork, close and unmap before sending. The receiver has no
 * inherited mapping or file descriptor for these compiled rule bytes. */
static mach_port_t make_rule_list(void) {
    FILE *f = tmpfile();
    assert(f);
    for (unsigned i = 0; i < RULE_BYTES; i++) assert(fputc(i % 251, f) != EOF);
    assert(!fflush(f));
    void *view = lsk_mmap(NULL, RULE_BYTES, PROT_READ, MAP_PRIVATE, fileno(f), 0);
    assert(view != MAP_FAILED);
    assert(!fclose(f));
    uint64_t size = RULE_BYTES;
    mach_port_t entry = 0;
    assert(!lsk_mach_make_memory_entry_64(task, &size, (uintptr_t)view, 0x00500041, &entry, 0));
    assert(size == VM_PAGE_ROUND_UP(RULE_BYTES));
    assert(!lsk_mach_vm_deallocate(task, (uintptr_t)view, size));
    return entry;
}

static void check_rule_list(mach_port_t entry) {
    uint64_t addr = 0;
    assert(lsk_mach_vm_map(task, &addr, RULE_BYTES, 0, 0x100001, entry, 0, 0, 3, 3, 2) == KERN_PROTECTION_FAILURE);
    assert(!lsk_mach_vm_map(task, &addr, RULE_BYTES, 0, 0x100001, entry, 0, 0, 1, 1, 2));
    const uint8_t *p = (const void *)(uintptr_t)addr;
    for (unsigned i = 0; i < RULE_BYTES; i++) assert(p[i] == i % 251);
    for (unsigned i = RULE_BYTES; i < VM_PAGE_ROUND_UP(RULE_BYTES); i++) assert(!p[i]);
    assert(!lsk_mach_vm_deallocate(task, addr, RULE_BYTES));
}

static void check_anonymous_copy(void) {
    uint64_t address = 0;
    assert(!lsk_mach_vm_allocate(task, &address, 16384, VM_FLAGS_ANYWHERE));
    uint8_t *source = (void *)(uintptr_t)address;
    memcpy(source + 23, "blue", 4);
    source[27] = 0xff;
    uint64_t size = 4;
    mach_port_t entry = 0;
    assert(!lsk_mach_make_memory_entry_64(task, &size, address + 23, 0x00300041, &entry, 0));
    source[23] = 'g';
    uint64_t alias = 0;
    assert(!lsk_mach_vm_map(task, &alias, 4, 0, 0x100001, entry, 0, 0, 1, 1, 2));
    assert(!memcmp((const void *)(uintptr_t)alias, "blue", 5));
    assert(!lsk_mach_vm_deallocate(task, alias, 4));
    assert(!ipc_port_deallocate(task, entry));

    size = 4;
    entry = 0;
    assert(lsk_mach_make_memory_entry_64(task, &size, address, 0x00500043, &entry, 0) == KERN_NOT_SUPPORTED);
    assert(!lsk_mach_vm_deallocate(task, address, 16384));
    assert(lsk_mach_make_memory_entry_64(task, &size, address, 0x00300041, &entry, 0) == KERN_INVALID_ADDRESS);
    assert(size == 4 && !entry);
}

static void child(int fd) {
    task = ipc_task_self();
    mach_port_t bootstrap, service = new_receive();
    assert(!ipc_relay_child(fd, &bootstrap));
    pid_t parent = getppid();
    message m = receive(bootstrap, HELLO, parent);
    mach_port_t ui = body_port(&m, 0);
    check_rule_list(body_port(&m, 1));
    assert(!ipc_port_deallocate(task, body_port(&m, 1)));
    m = header(PONG, m.h.msgh_remote_port, MACH_MSG_TYPE_MOVE_SEND_ONCE, 0, 0);
    add_port(&m, service, MACH_MSG_TYPE_MAKE_SEND);
    send_message(&m);

    open_surface_root();
    uint8_t *amber, *blue;
    unsigned amber_id = create_tile(&amber), blue_id = create_tile(&blue);
    lock_surface(amber_id, 0); fill(amber, AMBER); lock_surface(amber_id, 1);
    lock_surface(blue_id, 0); fill(blue, BLUE); lock_surface(blue_id, 1);

    /* SharedMemory::allocate is a purgable mach_vm_allocate. */
    uint64_t shm = 0, shm_sz = 16384;
    assert(lsk_mach_vm_allocate(task, &shm, shm_sz, VM_FLAGS_ANYWHERE | VM_FLAGS_PURGABLE) == KERN_SUCCESS);
    strcpy((char *)(uintptr_t)shm, "layer-tree:tile0=amber,tile1=blue");
    uint32_t entry = 0;
    assert(lsk_mach_make_memory_entry_64(task, &shm_sz, shm, 0x00500043, &entry, 0) == KERN_SUCCESS);

    m = header(COMMIT_LAYER_TREE, ui, MACH_MSG_TYPE_COPY_SEND, 0, 0);
    add_port(&m, surface_port(amber_id), MACH_MSG_TYPE_MOVE_SEND);
    add_port(&m, surface_port(blue_id), MACH_MSG_TYPE_MOVE_SEND);
    add_port(&m, entry, MACH_MSG_TYPE_MOVE_SEND);
    send_message(&m);

    /* Next rendering update repaints the amber tile in place. */
    m = receive(service, PAINT2, parent);
    fill(amber, GREEN);
    mach_port_t done = m.h.msgh_remote_port;
    m = header(PAINT2, done, MACH_MSG_TYPE_MOVE_SEND_ONCE, 0, 0);
    send_message(&m);
    (void)receive(service, QUIT, parent);
    ipc_lock();
    assert(!iosurface_trap_locked(IOSURFACE_TRAP_RELEASE, amber_id, 0, NULL));
    assert(!iosurface_trap_locked(IOSURFACE_TRAP_RELEASE, blue_id, 0, NULL));
    ipc_unlock();
    assert(lsk_mach_vm_deallocate(task, shm, 16384) == KERN_SUCCESS);
}

static uint8_t *lookup_tile(mach_port_t port, unsigned *id) {
    uint8_t result[IOSURFACE_RESULT_SIZE_23G90];
    iokit_method_call c = {.selector = IOSURFACE_SEL_LOOKUP_FROM_PORT, .scalar_in = {port},
        .scalar_in_cnt = 1, .struct_out = result, .struct_out_cap = sizeof(result)};
    surface_call(&c);
    assert(get64(result + 0x28) == TILE && get64(result + 0x30) == TILE);
    assert(get32(result + 0x48) == IOSURFACE_FOURCC_BGRA);
    *id = get32(result + 0x18);
    return (uint8_t *)(uintptr_t)get64(result);
}

int main(void) {
    alarm(20);
    int fd[2];
    assert(!ipc_relay_pair(fd));
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) { close(fd[0]); child(fd[1]); _exit(0); }
    close(fd[1]);
    task = ipc_task_self();
    mach_port_t bootstrap, ui = new_receive(), reply = new_receive();
    assert(!ipc_relay_parent(fd[0], &bootstrap));
    message m = header(HELLO, bootstrap, MACH_MSG_TYPE_COPY_SEND, reply, MACH_MSG_TYPE_MAKE_SEND_ONCE);
    add_port(&m, ui, MACH_MSG_TYPE_MAKE_SEND);
    add_port(&m, make_rule_list(), MACH_MSG_TYPE_MOVE_SEND);
    check_anonymous_copy();
    send_message(&m);
    m = receive(reply, PONG, pid);
    mach_port_t service = body_port(&m, 0);

    open_surface_root();
    m = receive(ui, COMMIT_LAYER_TREE, pid);
    assert(m.words[6] == 3);
    unsigned amber_id, blue_id;
    uint8_t *amber = lookup_tile(body_port(&m, 0), &amber_id);
    uint8_t *blue = lookup_tile(body_port(&m, 1), &blue_id);
    assert(amber_id != blue_id);
    lock_surface(amber_id, 0); expect(amber, AMBER); lock_surface(amber_id, 1);
    lock_surface(blue_id, 0); expect(blue, BLUE); lock_surface(blue_id, 1);
    uint64_t va = 0;
    assert(lsk_mach_vm_map(task, &va, 16384, 0, 0x100001, body_port(&m, 2), 0, 0,
                           VM_PROT_READ, VM_PROT_READ, 2) == KERN_SUCCESS);
    assert(!strcmp((const char *)(uintptr_t)va, "layer-tree:tile0=amber,tile1=blue"));
    assert(lsk_mach_vm_deallocate(task, va, 16384) == KERN_SUCCESS);
    ipc_msg_destroy(&m); /* the looked-up clients keep the backing alive */

    m = header(PAINT2, service, MACH_MSG_TYPE_COPY_SEND, reply, MACH_MSG_TYPE_MAKE_SEND_ONCE);
    send_message(&m);
    (void)receive(reply, PAINT2, pid);
    expect(amber, GREEN); /* same memfd, not a snapshot copy */
    expect(blue, BLUE);

    m = header(QUIT, service, MACH_MSG_TYPE_COPY_SEND, 0, 0);
    send_message(&m);
    int st;
    assert(waitpid(pid, &st, 0) == pid && WIFEXITED(st) && !WEXITSTATUS(st));
    ipc_lock();
    assert(!iosurface_trap_locked(IOSURFACE_TRAP_RELEASE, amber_id, 0, NULL));
    assert(!iosurface_trap_locked(IOSURFACE_TRAP_RELEASE, blue_id, 0, NULL));
    assert(!iosurface_surface_count());
    ipc_unlock();
    puts("webkit_iosurface_xfer_test: verified 713504 rule bytes, VM copy isolation and live tile repaint");
    return 0;
}
