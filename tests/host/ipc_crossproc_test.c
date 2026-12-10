/* Two independent Mach namespaces, real Unix sockets, memfds and mappings.
 * Only the bootstrap seqpacket pair exists before fork; all other rights and
 * both IOSurface clients are created afterwards. No polling/sleep handshake. */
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

enum {
    PING = 1000, PONG, OOL, ECHO, SURFACE, VERIFY, ACK, QUIT, BURST,
    SHM_SEM_REQ = 3837, LOG_STREAM = 3838, MIXED_REQ = 3839, MIXED_REP = 3840, MIXED_DONE = 3841,
    NBYTES = 1024 * 1024 + 39
};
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
static uint8_t pattern(unsigned i) { return i * 31 + (i >> 11); }
static unsigned open_fds(void) {
    DIR *dir = opendir("/proc/self/fd");
    assert(dir);
    unsigned n = 0;
    while (readdir(dir)) ++n;
    closedir(dir);
    return n;
}
static message ool_message(unsigned id, mach_port_t dest, unsigned disp, mach_port_t reply, uint8_t *bytes) {
    message m = header(id, dest, disp, reply, reply ? MACH_MSG_TYPE_MAKE_SEND_ONCE : 0);
    mach_msg_ool_descriptor_t d = {.address = (uintptr_t)bytes, .size = NBYTES, .deallocate = 1, .type = MACH_MSG_OOL_DESCRIPTOR};
    m.h.msgh_bits |= MACH_MSGH_BITS_COMPLEX;
    m.words[6] = 1;
    memcpy(m.bytes + 28, &d, sizeof(d));
    m.h.msgh_size = 44;
    return m;
}
static uint8_t *ool_bytes(const message *m) {
    mach_msg_ool_descriptor_t d;
    assert(m->words[6] == 1 && m->h.msgh_size == 44);
    memcpy(&d, m->bytes + 28, sizeof(d));
    assert(d.type == MACH_MSG_OOL_DESCRIPTOR && d.deallocate && d.size == NBYTES);
    return (void *)(uintptr_t)d.address;
}

static void child(int fd) {
    task = ipc_task_self();
    mach_port_t bootstrap, service = new_receive();
    assert(!ipc_relay_child(fd, &bootstrap));
    want_type(bootstrap, MACH_PORT_TYPE_RECEIVE);
    pid_t parent = getppid();
    message m = receive(bootstrap, PING, parent);
    want_type(m.h.msgh_remote_port, MACH_PORT_TYPE_SEND_ONCE);
    mach_port_t once = m.h.msgh_remote_port;
    mach_port_t callback = body_port(&m, 0);
    assert(callback == body_port(&m, 1)); /* same receiver, coalesced send urefs */
    assert(!ipc_port_deallocate(task, callback));
    assert(body_port(&m, 2) == bootstrap && !ipc_port_deallocate(task, bootstrap));
    mach_msg_port_descriptor_t unused_once;
    memcpy(&unused_once, m.bytes + 28 + 3 * sizeof(unused_once), sizeof(unused_once));
    assert(unused_once.disposition == MACH_MSG_TYPE_PORT_SEND_ONCE);
    assert(!ipc_port_deallocate(task, unused_once.name));
    mach_port_t ephemeral = new_receive();
    m = header(PONG, once, MACH_MSG_TYPE_MOVE_SEND_ONCE, 0, 0);
    add_port(&m, service, MACH_MSG_TYPE_MAKE_SEND);
    add_port(&m, callback, MACH_MSG_TYPE_COPY_SEND);
    add_port(&m, ephemeral, MACH_MSG_TYPE_MAKE_SEND);
    send_message(&m);
    assert(ipc_port_type(task, once, &(int){0}) == KERN_INVALID_NAME);

    m = receive(service, OOL, parent);
    uint8_t *data = ool_bytes(&m);
    for (unsigned i = 0; i < NBYTES; ++i) { assert(data[i] == pattern(i)); data[i] ^= 0xa5; }
    m = ool_message(ECHO, m.h.msgh_remote_port, MACH_MSG_TYPE_MOVE_SEND_ONCE, 0, data);
    send_message(&m);

    open_surface_root();
    static const char xml[] = "<dict><key>Width</key><integer>9</integer><key>Height</key><integer>3</integer>"
        "<key>PixelFormat</key><integer>1111970369</integer><key>Offset</key><integer>64</integer>"
        "<key>PlaneInfo</key><array><dict><key>PlaneOffset</key><integer>128</integer></dict></array></dict>";
    uint8_t result[IOSURFACE_RESULT_SIZE_23G90];
    iokit_method_call c = {.selector = IOSURFACE_SEL_CREATE, .scalar_in_cnt = 1, .struct_in = (const void *)xml,
        .struct_in_len = sizeof(xml) - 1, .struct_out = result, .struct_out_cap = sizeof(result)};
    surface_call(&c);
    unsigned id = get32(result + 0x18);
    uint8_t *pixel = (uint8_t *)(uintptr_t)get64(result) + 128 + 64 * 2 + 8 * 4;
    memcpy(pixel, "\x0b\x9e\xf5\xff", 4);
    c = (iokit_method_call){.selector = IOSURFACE_SEL_CREATE_PORT, .scalar_in = {id}, .scalar_in_cnt = 1, .scalar_out_cap = 1};
    surface_call(&c);
    m = header(SURFACE, callback, MACH_MSG_TYPE_MOVE_SEND, 0, 0);
    add_port(&m, (mach_port_t)c.scalar_out[0], MACH_MSG_TYPE_MOVE_SEND);
    send_message(&m);
    m = receive(service, VERIFY, parent);
    assert(!memcmp(pixel, "\x4a\xa3\x16\xff", 4));
    assert(!ipc_port_destroy(task, ephemeral)); /* peer still alive */
    ipc_lock();
    assert(!iosurface_trap_locked(IOSURFACE_TRAP_RELEASE, id, 0, NULL));
    assert(!iosurface_surface_count()); /* MOVE_SEND handed off the last local port */
    ipc_unlock();
    m = header(ACK, m.h.msgh_remote_port, MACH_MSG_TYPE_MOVE_SEND_ONCE, 0, 0);
    send_message(&m);
    for (unsigned i = 0; i < 80; ++i) {
        m = receive(service, BURST, parent);
        assert(m.h.msgh_size == 4000 && m.words[6] == i);
    }

    /* Cross-process WebCore::SharedMemory (VM_FLAGS_PURGABLE + mach_make_memory_entry_64)
     * + two IPC::Semaphores in one WebProcessProxy_CreateLogStream (3838) message. */
    m = receive(service, SHM_SEM_REQ, parent);
    uint64_t shm_addr = 0, shm_sz = 65536;
    assert(lsk_mach_vm_allocate(task, &shm_addr, shm_sz, VM_FLAGS_ANYWHERE | VM_FLAGS_PURGABLE) == KERN_SUCCESS);
    assert(shm_addr != 0);
    strcpy((char *)(uintptr_t)shm_addr, "webcontent-stream-init");
    uint32_t shm_port = MACH_PORT_NULL;
    assert(lsk_mach_make_memory_entry_64(task, &shm_sz, shm_addr, 0x00500043, &shm_port, 0) == KERN_SUCCESS);
    assert(shm_port != MACH_PORT_NULL && shm_sz == 65536);
    uint32_t sem_wake = MACH_PORT_NULL, sem_reply = MACH_PORT_NULL;
    assert(lsk_semaphore_create(task, &sem_wake, 0, 0) == KERN_SUCCESS && sem_wake != MACH_PORT_NULL);
    assert(lsk_semaphore_create(task, &sem_reply, 0, 0) == KERN_SUCCESS && sem_reply != MACH_PORT_NULL);
    uint32_t ktype = 0;
    assert(ipc_port_kernel_object(task, shm_port, &ktype, NULL) == KERN_SUCCESS && ktype == PORT_KOBJECT_MEM_ENTRY);
    assert(ipc_port_kernel_object(task, sem_wake, &ktype, NULL) == KERN_SUCCESS && ktype == PORT_KOBJECT_SEMAPHORE);
    assert(ipc_port_kernel_object(task, sem_reply, &ktype, NULL) == KERN_SUCCESS && ktype == PORT_KOBJECT_SEMAPHORE);

    /* Negative control: invalid disposition on mem_entry/semaphore rolls back cleanly. */
    message bad_desc = header(LOG_STREAM, m.h.msgh_remote_port, MACH_MSG_TYPE_MOVE_SEND_ONCE, 0, 0);
    add_port(&bad_desc, shm_port, MACH_MSG_TYPE_MOVE_RECEIVE);
    assert(ipc_msg(&bad_desc, MACH_SEND_MSG, bad_desc.h.msgh_size, 0, 0, 0, 0, NULL, 0) == MACH_SEND_INVALID_RIGHT);
    bad_desc = header(LOG_STREAM, m.h.msgh_remote_port, MACH_MSG_TYPE_MOVE_SEND_ONCE, 0, 0);
    add_port(&bad_desc, sem_wake, MACH_MSG_TYPE_MOVE_RECEIVE);
    assert(ipc_msg(&bad_desc, MACH_SEND_MSG, bad_desc.h.msgh_size, 0, 0, 0, 0, NULL, 0) == MACH_SEND_INVALID_RIGHT);
    want_type(shm_port, MACH_PORT_TYPE_SEND);
    want_type(sem_wake, MACH_PORT_TYPE_SEND);

    /* Send mem_entry (MOVE_SEND) + 2 semaphores (COPY_SEND) in one relayed message. */
    mach_port_t log_reply = m.h.msgh_remote_port;
    m = header(LOG_STREAM, log_reply, MACH_MSG_TYPE_MOVE_SEND_ONCE, 0, 0);
    add_port(&m, shm_port, MACH_MSG_TYPE_MOVE_SEND);
    add_port(&m, sem_wake, MACH_MSG_TYPE_COPY_SEND);
    add_port(&m, sem_reply, MACH_MSG_TYPE_COPY_SEND);
    send_message(&m);
    assert(ipc_port_type(task, shm_port, &(int){0}) == KERN_INVALID_NAME);

    /* Timedwait negative controls before parent signals sem_reply. */
    assert(lsk_semaphore_timedwait(sem_reply, (struct mach_timespec){0, 1000000000}) == KERN_INVALID_VALUE);
    assert(lsk_semaphore_timedwait(sem_reply, (struct mach_timespec){0, -1}) == KERN_INVALID_VALUE);
    assert(lsk_semaphore_timedwait(sem_reply, (struct mach_timespec){0, 0}) == KERN_OPERATION_TIMED_OUT);
    struct timespec ts0, ts1;
    clock_gettime(CLOCK_MONOTONIC, &ts0);
    assert(lsk_semaphore_timedwait(sem_reply, (struct mach_timespec){0, 20000000}) == KERN_OPERATION_TIMED_OUT);
    clock_gettime(CLOCK_MONOTONIC, &ts1);
    uint64_t elapsed_ns = (uint64_t)(ts1.tv_sec - ts0.tv_sec) * 1000000000ULL + (uint64_t)(ts1.tv_nsec - ts0.tv_nsec);
    assert(elapsed_ns >= 20000000ULL);

    /* Live cross-process shm write + semaphore wakeup round 1. */
    strcpy((char *)(uintptr_t)(shm_addr + 16384), "ping-from-child-0x5a");
    assert(lsk_semaphore_signal(sem_wake) == KERN_SUCCESS);
    assert(lsk_semaphore_wait(sem_reply) == KERN_SUCCESS);
    assert(strcmp((const char *)(uintptr_t)(shm_addr + 32768), "pong-from-parent-0xa5") == 0);

    /* Multi-permit timedwait round 2 + wait_signal handoff. */
    assert(lsk_semaphore_timedwait(sem_reply, (struct mach_timespec){5, 0}) == KERN_SUCCESS);
    assert(lsk_semaphore_timedwait(sem_reply, (struct mach_timespec){5, 0}) == KERN_SUCCESS);
    assert(lsk_semaphore_timedwait(sem_reply, (struct mach_timespec){0, 0}) == KERN_OPERATION_TIMED_OUT);
    assert(strcmp((const char *)(uintptr_t)(shm_addr + 49152), "round2-live-bytes") == 0);
    assert(lsk_semaphore_wait_signal(sem_reply, sem_wake) == KERN_SUCCESS);
    assert(strcmp((const char *)(uintptr_t)shm_addr, "handoff-ok") == 0);

    /* Destroy semaphores and verify subsequent operations fail cleanly. */
    assert(lsk_semaphore_destroy(task, sem_wake) == KERN_SUCCESS);
    assert(lsk_semaphore_destroy(task, sem_reply) == KERN_SUCCESS);
    assert(lsk_semaphore_destroy(task, sem_wake) == KERN_INVALID_ARGUMENT);
    assert(lsk_semaphore_signal(sem_wake) == KERN_INVALID_ARGUMENT);
    assert(lsk_semaphore_wait(sem_reply) == KERN_INVALID_ARGUMENT);
    assert(lsk_mach_vm_deallocate(task, shm_addr, shm_sz) == KERN_SUCCESS);

    /* Combined IOSurface + read-only subrange MAP_MEM_NAMED_CREATE + semaphore in ONE message. */
    m = receive(service, MIXED_REQ, parent);
    uint64_t named_sz = 32768, named_va = 0, sub_sz = 16384;
    uint32_t named_entry = MACH_PORT_NULL, ro_sub = MACH_PORT_NULL, init_sem = MACH_PORT_NULL;
    assert(lsk_mach_make_memory_entry_64(0, &named_sz, 0, VM_PROT_READ | VM_PROT_WRITE | MAP_MEM_NAMED_CREATE,
                                         &named_entry, 0) == KERN_SUCCESS && named_sz == 32768);
    assert(lsk_mach_vm_map(task, &named_va, named_sz, 0, VM_FLAGS_ANYWHERE, named_entry, 0, 0,
                           VM_PROT_READ | VM_PROT_WRITE, VM_PROT_READ | VM_PROT_WRITE, 2) == KERN_SUCCESS);
    strcpy((char *)(uintptr_t)named_va, "page0-ignored");
    strcpy((char *)(uintptr_t)(named_va + 16384), "subrange-page1-live");
    assert(lsk_mach_make_memory_entry_64(task, &sub_sz, 16384, VM_PROT_READ, &ro_sub, named_entry) == KERN_SUCCESS);
    assert(ipc_port_deallocate(task, named_entry) == KERN_SUCCESS);
    c = (iokit_method_call){.selector = IOSURFACE_SEL_CREATE, .scalar_in_cnt = 1, .struct_in = (const void *)xml,
        .struct_in_len = sizeof(xml) - 1, .struct_out = result, .struct_out_cap = sizeof(result)};
    surface_call(&c);
    unsigned id2 = get32(result + 0x18);
    uint8_t *pixel2 = (uint8_t *)(uintptr_t)get64(result) + 128 + 64 * 2 + 8 * 4;
    memcpy(pixel2, "\x11\x22\x33\xff", 4);
    c = (iokit_method_call){.selector = IOSURFACE_SEL_CREATE_PORT, .scalar_in = {id2}, .scalar_in_cnt = 1, .scalar_out_cap = 1};
    surface_call(&c);
    assert(lsk_semaphore_create(task, &init_sem, 0, 1) == KERN_SUCCESS);
    mach_port_t mixed_reply = m.h.msgh_remote_port;
    m = header(MIXED_REP, mixed_reply, MACH_MSG_TYPE_MOVE_SEND_ONCE, 0, 0);
    add_port(&m, (mach_port_t)c.scalar_out[0], MACH_MSG_TYPE_MOVE_SEND);
    add_port(&m, ro_sub, MACH_MSG_TYPE_MOVE_SEND);
    add_port(&m, init_sem, MACH_MSG_TYPE_MOVE_SEND);
    send_message(&m);
    (void)receive(service, MIXED_DONE, parent);
    ipc_lock();
    assert(!iosurface_trap_locked(IOSURFACE_TRAP_RELEASE, id2, 0, NULL));
    assert(!iosurface_surface_count());
    ipc_unlock();
    assert(lsk_mach_vm_deallocate(task, named_va, named_sz) == KERN_SUCCESS);

    (void)receive(service, QUIT, parent);
}

struct term_wait_ctx {
    uint32_t sem;
    pthread_barrier_t ready;
    int result;
};
static void *term_waiter(void *arg) {
    struct term_wait_ctx *ctx = arg;
    int rc = pthread_barrier_wait(&ctx->ready);
    assert(rc == 0 || rc == PTHREAD_BARRIER_SERIAL_THREAD);
    ctx->result = lsk_semaphore_wait(ctx->sem);
    return NULL;
}
static void test_local_ipc_sem_terminate(void) {
    uint32_t sem = MACH_PORT_NULL;
    assert(lsk_semaphore_create(task, &sem, 0, 0) == KERN_SUCCESS);
    struct term_wait_ctx ctx = { .sem = sem, .result = -1 };
    assert(pthread_barrier_init(&ctx.ready, NULL, 2) == 0);
    pthread_t thr;
    assert(pthread_create(&thr, NULL, term_waiter, &ctx) == 0);
    int rc = pthread_barrier_wait(&ctx.ready);
    assert(rc == 0 || rc == PTHREAD_BARRIER_SERIAL_THREAD);
    struct timespec pause = {0, 15000000};
    assert(nanosleep(&pause, NULL) == 0);
    assert(lsk_semaphore_destroy(task, sem) == KERN_SUCCESS);
    assert(pthread_join(thr, NULL) == 0);
    assert(ctx.result == KERN_TERMINATED);
    assert(pthread_barrier_destroy(&ctx.ready) == 0);
}

int ipc_relay_fd_owned(int fd);

int main(void) {
    alarm(20);
    unsigned initial_fds = open_fds();
    int fd[2];
    assert(!ipc_relay_pair(fd));
    assert((fcntl(fd[0], F_GETFD) & FD_CLOEXEC) && (fcntl(fd[1], F_GETFD) & FD_CLOEXEC));
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) { close(fd[0]); child(fd[1]); _exit(0); }
    close(fd[1]);
    task = ipc_task_self();
    mach_port_t bootstrap, callback = new_receive(), reply = new_receive(), set;
    assert(!ipc_relay_parent(fd[0], &bootstrap));
    want_type(bootstrap, MACH_PORT_TYPE_SEND);
    assert(!ipc_port_allocate(task, MACH_PORT_RIGHT_PORT_SET, &set) && !ipc_port_insert_member(task, reply, set));
    mach_port_t abandoned = new_receive();
    message m = header(PING, bootstrap, MACH_MSG_TYPE_COPY_SEND, reply, MACH_MSG_TYPE_MAKE_SEND_ONCE);
    add_port(&m, callback, MACH_MSG_TYPE_MAKE_SEND);
    add_port(&m, callback, MACH_MSG_TYPE_MAKE_SEND);
    add_port(&m, bootstrap, MACH_MSG_TYPE_COPY_SEND);
    add_port(&m, abandoned, MACH_MSG_TYPE_MAKE_SEND_ONCE);
    send_message(&m);
    m = receive(set, PONG, pid);
    assert(m.h.msgh_local_port == reply && body_port(&m, 1) == callback);
    assert(!ipc_port_deallocate(task, callback));
    mach_port_t service = body_port(&m, 0);
    mach_port_t no_senders = new_receive();
    assert(!ipc_port_request_notification(task, callback, MACH_NOTIFY_NO_SENDERS, 0, no_senders, MACH_MSG_TYPE_MAKE_SEND_ONCE, NULL));
    mach_port_t ephemeral = body_port(&m, 2), early_death = new_receive();
    assert(!ipc_port_request_notification(task, ephemeral, MACH_NOTIFY_DEAD_NAME, 0, early_death, MACH_MSG_TYPE_MAKE_SEND_ONCE, NULL));
    want_type(service, MACH_PORT_TYPE_SEND);
    (void)receive(abandoned, MACH_NOTIFY_SEND_ONCE, 0);
    /* 085: every live relay socket is registered so the guest close()/dup2()
     * guard can refuse it; each registered fd is open. */
    {
        unsigned owned = 0;
        for (int i = 0; i < 1024; ++i)
            if (ipc_relay_fd_owned(i)) { assert(fcntl(i, F_GETFD) >= 0); ++owned; }
        assert(owned >= 3);
        assert(!ipc_relay_fd_owned(-1) && !ipc_relay_fd_owned(0) && !ipc_relay_fd_owned(1 << 20));
    }

    uint8_t *data = mmap(NULL, NBYTES, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(data != MAP_FAILED);
    for (unsigned i = 0; i < NBYTES; ++i) data[i] = pattern(i);
    m = ool_message(OOL, service, MACH_MSG_TYPE_COPY_SEND, reply, data);
    message bad = m;
    add_port(&bad, callback, MACH_MSG_TYPE_MOVE_RECEIVE);
    assert(ipc_msg(&bad, MACH_SEND_MSG, bad.h.msgh_size, 0, 0, 0, 0, NULL, 0) == MACH_SEND_INVALID_TYPE);
    want_type(callback, MACH_PORT_TYPE_RECEIVE);
    assert(data[NBYTES-1] == pattern(NBYTES-1)); /* failed send rolled back */
    send_message(&m);
    m = receive(set, ECHO, pid);
    data = ool_bytes(&m);
    for (unsigned i = 0; i < NBYTES; ++i) assert(data[i] == (uint8_t)(pattern(i) ^ 0xa5));
    ipc_msg_destroy(&m);

    open_surface_root();
    m = receive(callback, SURFACE, pid);
    (void)receive(no_senders, MACH_NOTIFY_NO_SENDERS, 0);
    uint8_t result[IOSURFACE_RESULT_SIZE_23G90];
    iokit_method_call c = {.selector = IOSURFACE_SEL_LOOKUP_FROM_PORT, .scalar_in = {body_port(&m, 0)},
        .scalar_in_cnt = 1, .struct_out = result, .struct_out_cap = sizeof(result)};
    surface_call(&c);
    uint32_t sid = get32(result + 0x18);
    assert(get64(result + 0x28) == 9 && get64(result + 0x30) == 3 && get64(result + 0x38) == 64);
    assert(get32(result + 0x48) == IOSURFACE_FOURCC_BGRA && get32(result + 0x58) == 1);
    assert(get64(result + 0x88 + 0x18) == 128 && get64(result + 0x88 + 0x20) == 64);
    uint8_t *pixel = (uint8_t *)(uintptr_t)get64(result) + 128 + 64 * 2 + 8 * 4;
    assert(!memcmp(pixel, "\x0b\x9e\xf5\xff", 4));
    ipc_msg_destroy(&m); /* mapped client is independent of the Mach right */
    memcpy(pixel, "\x4a\xa3\x16\xff", 4);
    m = header(VERIFY, service, MACH_MSG_TYPE_COPY_SEND, reply, MACH_MSG_TYPE_MAKE_SEND_ONCE);
    send_message(&m);
    (void)receive(set, ACK, pid);
    (void)receive(early_death, MACH_NOTIFY_DEAD_NAME, 0);
    want_type(ephemeral, MACH_PORT_TYPE_DEAD_NAME);
    for (unsigned i = 0; i < 80; ++i) {
        m = header(BURST, service, MACH_MSG_TYPE_COPY_SEND, 0, 0);
        m.h.msgh_size = 4000;
        m.words[6] = i;
        send_message(&m);
    }

    /* Receive WebProcessProxy_CreateLogStream (3838): mem_entry + 2 Mach semaphores. */
    m = header(SHM_SEM_REQ, service, MACH_MSG_TYPE_COPY_SEND, reply, MACH_MSG_TYPE_MAKE_SEND_ONCE);
    send_message(&m);
    m = receive(set, LOG_STREAM, pid);
    mach_port_t shm_port = body_port(&m, 0);
    mach_port_t sem_wake = body_port(&m, 1);
    mach_port_t sem_reply = body_port(&m, 2);
    uint32_t ktype = 0;
    assert(ipc_port_kernel_object(task, shm_port, &ktype, NULL) == KERN_SUCCESS && ktype == PORT_KOBJECT_MEM_ENTRY);
    assert(ipc_port_kernel_object(task, sem_wake, &ktype, NULL) == KERN_SUCCESS && ktype == PORT_KOBJECT_SEMAPHORE);
    assert(ipc_port_kernel_object(task, sem_reply, &ktype, NULL) == KERN_SUCCESS && ktype == PORT_KOBJECT_SEMAPHORE);

    uint64_t mapped = 0;
    assert(lsk_mach_vm_map(task, &mapped, 65536, 0, VM_FLAGS_ANYWHERE, shm_port, 0, 0,
                           VM_PROT_READ | VM_PROT_WRITE, VM_PROT_READ | VM_PROT_WRITE, 2) == KERN_SUCCESS);
    assert(mapped != 0);
    assert(strcmp((const char *)(uintptr_t)mapped, "webcontent-stream-init") == 0);
    assert(lsk_semaphore_wait(sem_wake) == KERN_SUCCESS);
    assert(strcmp((const char *)(uintptr_t)(mapped + 16384), "ping-from-child-0x5a") == 0);
    strcpy((char *)(uintptr_t)(mapped + 32768), "pong-from-parent-0xa5");
    assert(lsk_semaphore_signal(sem_reply) == KERN_SUCCESS);

    strcpy((char *)(uintptr_t)(mapped + 49152), "round2-live-bytes");
    assert(lsk_semaphore_signal(sem_reply) == KERN_SUCCESS);
    assert(lsk_semaphore_signal(sem_reply) == KERN_SUCCESS);
    assert(lsk_semaphore_wait(sem_wake) == KERN_SUCCESS);
    strcpy((char *)(uintptr_t)mapped, "handoff-ok");
    assert(lsk_semaphore_signal(sem_reply) == KERN_SUCCESS);
    assert(lsk_mach_vm_deallocate(task, mapped, 65536) == KERN_SUCCESS);
    assert(ipc_port_deallocate(task, shm_port) == KERN_SUCCESS);
    assert(ipc_port_deallocate(task, sem_wake) == KERN_SUCCESS);
    assert(ipc_port_deallocate(task, sem_reply) == KERN_SUCCESS);

    /* Combined IOSurface + read-only subrange mem_entry + pre-signaled semaphore in ONE message. */
    m = header(MIXED_REQ, service, MACH_MSG_TYPE_COPY_SEND, reply, MACH_MSG_TYPE_MAKE_SEND_ONCE);
    send_message(&m);
    m = receive(set, MIXED_REP, pid);
    mach_port_t surf2_port = body_port(&m, 0);
    mach_port_t ro_sub = body_port(&m, 1);
    mach_port_t init_sem = body_port(&m, 2);
    uint8_t result2[IOSURFACE_RESULT_SIZE_23G90];
    iokit_method_call c2 = {.selector = IOSURFACE_SEL_LOOKUP_FROM_PORT, .scalar_in = {surf2_port},
        .scalar_in_cnt = 1, .struct_out = result2, .struct_out_cap = sizeof(result2)};
    surface_call(&c2);
    uint32_t sid2 = get32(result2 + 0x18);
    uint8_t *pixel2 = (uint8_t *)(uintptr_t)get64(result2) + 128 + 64 * 2 + 8 * 4;
    assert(!memcmp(pixel2, "\x11\x22\x33\xff", 4));
    uint64_t ro_va = 0;
    assert(lsk_mach_vm_map(task, &ro_va, 16384, 0, VM_FLAGS_ANYWHERE, ro_sub, 0, 0,
                           VM_PROT_READ | VM_PROT_WRITE, VM_PROT_READ | VM_PROT_WRITE, 2) == KERN_PROTECTION_FAILURE);
    assert(ro_va == 0);
    assert(lsk_mach_vm_map(task, &ro_va, 16384, 0, VM_FLAGS_ANYWHERE, ro_sub, 0, 0,
                           VM_PROT_READ, VM_PROT_READ, 2) == KERN_SUCCESS && ro_va != 0);
    assert(strcmp((const char *)(uintptr_t)ro_va, "subrange-page1-live") == 0);
    assert(lsk_semaphore_timedwait(init_sem, (struct mach_timespec){0, 0}) == KERN_SUCCESS);
    assert(lsk_semaphore_timedwait(init_sem, (struct mach_timespec){0, 0}) == KERN_OPERATION_TIMED_OUT);
    assert(lsk_mach_vm_deallocate(task, ro_va, 16384) == KERN_SUCCESS);
    ipc_msg_destroy(&m);
    ipc_lock();
    assert(!iosurface_trap_locked(IOSURFACE_TRAP_RELEASE, sid2, 0, NULL));
    ipc_unlock();
    m = header(MIXED_DONE, service, MACH_MSG_TYPE_COPY_SEND, 0, 0);
    send_message(&m);

    test_local_ipc_sem_terminate();

    mach_port_t dead = new_receive();
    assert(!ipc_port_request_notification(task, service, MACH_NOTIFY_DEAD_NAME, 0, dead, MACH_MSG_TYPE_MAKE_SEND_ONCE, NULL));
    m = header(QUIT, service, MACH_MSG_TYPE_COPY_SEND, 0, 0);
    send_message(&m);
    int status;
    assert(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && !WEXITSTATUS(status));
    m = receive(dead, MACH_NOTIFY_DEAD_NAME, 0);
    assert(m.words[8] == service);
    want_type(service, MACH_PORT_TYPE_DEAD_NAME);
    assert(ipc_msg(&(message){.h={.msgh_remote_port=service,.msgh_bits=MACH_MSG_TYPE_COPY_SEND}},
        MACH_SEND_MSG, 24, 0, 0, 0, 0, NULL, 0) == MACH_SEND_INVALID_DEST);
    assert(!memcmp(pixel, "\x4a\xa3\x16\xff", 4));
    ipc_lock();
    assert(!iosurface_trap_locked(IOSURFACE_TRAP_RELEASE, sid, 0, NULL));
    assert(iosurface_surface_count() == 0);
    ipc_unlock();
    mach_port_t names[] = {callback, bootstrap, reply, ephemeral, early_death, service, abandoned, dead, no_senders, set};
    for (unsigned i = 0; i < sizeof(names) / sizeof(*names); ++i) assert(!ipc_port_destroy(task, names[i]));
    assert(open_fds() == initial_fds + 1); /* process-wide epoll worker only */
    for (int i = 0; i < 1024; ++i) assert(!ipc_relay_fd_owned(i)); /* every closed relay fd unregistered */
    puts("PASS cross-process Mach RPC, port sets, right handoff/rollback, OOL, IOSurface BGRA, PORT_KOBJECT_MEM_ENTRY, IPC::Semaphore, peer death");
    return 0;
}
