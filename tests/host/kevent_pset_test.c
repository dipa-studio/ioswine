/* kevent_pset_test: EVFILT_MACHPORT knotes on port sets (task 016).
 *
 * The defect: kevent_machport_notify matched knotes only by exact port
 * ident, so a knote registered for a port SET never fired when a message
 * arrived on a member port (XNU fires it: filt_machportprocess on a set).
 * The same gap existed at attach time: ipc_port_peek_size returned 0 for
 * a set, so a knote registered after a message was already queued never
 * fired level-triggered either.
 *
 * The test drives the REAL kevent.c + ipc.c (host build, see the build
 * command below) through the public path: allocate ports and a set with
 * ipc.c, register knotes with kevent_apply_changes, send plain messages
 * with ipc_msg, and observe workq_dispatch_kevent calls (stubbed here to
 * record delivered events). It FAILS on the unpatched tree (tests 1, 4, 6
 * and the fuzz loop) and PASSES on the patched tree.
 *
 * Build: overlay the deliverable src/ onto a copy of the tree's
 * libsystem_kernel/src, then compile the test against that copy.
 * From the src-1115 tree root, with this delivery applied (deliver/
 * copied over the tree, or the patched files in place):
 *   B=build/hosttests-016; mkdir -p $B/src
 *   cp libsystem_kernel/src/*.[ch] $B/src/
 *   cp deliver/src/* $B/src/            # patched kevent.c, ipc.c, ipc.h
 *   cp deliver/tests/host/host-shim/linux.h $B/src/linux.h
 *   cc -std=gnu11 -O1 -g -w -fsanitize=address,undefined \
 *      -fno-sanitize-recover=all -DKEVENT_HOST_TEST=1 \
 *      -iquote $B/src -iquote tests/host \
 *      -o $B/kevent_pset_test deliver/tests/host/kevent_pset_test.c \
 *      $B/src/kevent.c $B/src/ipc.c -lpthread
 *   $B/kevent_pset_test
 *
 * KEVENT_HOST_TEST compiles out the aarch64 poller-clone trampoline in
 * kevent.c (the poller serves timer/fd knotes only; the test drives the
 * machport notify path directly). The host-shim linux.h maps the aarch64
 * syscall numbers kevent.c/ipc.c use onto x86_64 syscall() numbers.
 *
 * No Apple code, no device needed.
 */
#define _GNU_SOURCE
#include <assert.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/wait.h>
#include <pthread.h>
#include <time.h>
#include <unistd.h>

#include "workq.h"
#include "ipc.h"

/* ------------------------------------------------------------------ */
/* Stubs for symbols the real kevent.c / ipc.c need.                  */
/* ------------------------------------------------------------------ */

/* A 24 MHz counter with a different epoch from either Linux clock. Mach
 * ticks are opaque: even a value above 10^18 is not a Unix timestamp. */
static uint64_t clock_ns(clockid_t clock) {
    struct timespec ts;
    assert(clock_gettime(clock, &ts) == 0);
    return (uint64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}
uint64_t _mach_absolute_time(void) {
    return UINT64_C(2000000000000000000) + clock_ns(CLOCK_MONOTONIC) / 125 * 3;
}
static uint64_t test_suspend_ticks;
uint64_t _mach_continuous_time(void) {
    return _mach_absolute_time() + __atomic_load_n(&test_suspend_ticks, __ATOMIC_RELAXED);
}
int _mach_timebase_info(void *info) {
    uint32_t *p = (uint32_t *)info;
    p[0] = 125;
    p[1] = 3;
    return 0;
}
uint32_t _mach_thread_self(void) {
    return 0x303; /* main thread */
}
int _mach_vm_allocate(uint32_t target, uint64_t *address, uint64_t size, int flags) {
    (void)target;
    (void)flags;
    void *p = malloc(size ? size : 1);
    if (!p) return 6; /* KERN_RESOURCE_SHORTAGE */
    *address = (uint64_t)p;
    return 0;
}
int _mach_vm_deallocate(uint32_t target, uint64_t address, uint64_t size) {
    (void)target;
    (void)size;
    free((void *)address);
    return 0;
}
static int g_snapshot_inits;
void snapshot_init(void) {
    g_snapshot_inits++;
}
static int g_carender_inits;
void carender_init(void) {
    g_carender_inits++;
}

/* Kobject service handlers (launchd, BKS, svchost, fakeboard, IOKit,
 * hidsys, notifyd) live in other LSK files that this test does not
 * compile. The test never sends a message to a service port, so these
 * stubs are never called; they exist only to satisfy the linker. Each
 * returns 0 ("not handled"). */
int launchd_process_msg(const mach_msg_header_t *hdr, uint32_t send_size,
                        uint8_t *reply_buf, uint32_t max_reply_size,
                        uint32_t *out_reply_size) {
    (void)hdr; (void)send_size; (void)reply_buf; (void)max_reply_size;
    (void)out_reply_size;
    return 0;
}
int bks_display_process_msg(const mach_msg_header_t *hdr, uint32_t send_size,
                            uint8_t *reply_buf, uint32_t max_reply_size,
                            uint32_t *out_reply_size) {
    (void)hdr; (void)send_size; (void)reply_buf; (void)max_reply_size;
    (void)out_reply_size;
    return 0;
}
int svchost_process_msg(const mach_msg_header_t *hdr, uint32_t send_size,
                        uint8_t *reply_buf, uint32_t max_reply_size,
                        uint32_t *out_reply_size) {
    (void)hdr; (void)send_size; (void)reply_buf; (void)max_reply_size;
    (void)out_reply_size;
    return 0;
}
int iokit_process_msg(const mach_msg_header_t *hdr, uint32_t send_size,
                      uint8_t *reply_buf, uint32_t max_reply_size,
                      uint32_t *out_reply_size) {
    (void)hdr; (void)send_size; (void)reply_buf; (void)max_reply_size;
    (void)out_reply_size;
    return 0;
}
int hidsys_process_msg(const mach_msg_header_t *hdr, uint32_t send_size,
                       uint8_t *reply_buf, uint32_t max_reply_size,
                       uint32_t *out_reply_size) {
    (void)hdr; (void)send_size; (void)reply_buf; (void)max_reply_size;
    (void)out_reply_size;
    return 0;
}
int hidsys_is_enabled(void) {
    return 0;
}
int notifyd_process_msg(const mach_msg_header_t *msg, uint32_t send_size,
                        uint8_t *reply_buf, uint32_t reply_cap,
                        uint32_t *out_reply_size) {
    (void)send_size;
    if (msg->msgh_id != 500 || reply_cap < sizeof(*msg)) return 0;
    mach_msg_header_t reply = { .msgh_id = 600, .msgh_size = sizeof(reply) };
    memcpy(reply_buf, &reply, sizeof(reply));
    *out_reply_size = sizeof(reply);
    return 1;
}
void fakeboard_note_w00t(uint32_t service_port, uint32_t endpoint) {
    (void)service_port;
    (void)endpoint;
}
int fakeboard_next_callout(uint8_t *buf, uint32_t cap, uint32_t *out_len,
                           uint32_t *out_msgh_id) {
    (void)buf; (void)cap; (void)out_len; (void)out_msgh_id;
    return 0;
}
void set_errno(int err) {
    (void)err;
}

/* Workqueue stubs: record every dispatched kevent, deliver it. */
#define MAX_DELIVERED 64
struct delivered_ev {
    uint64_t ident;
    uint64_t data;
    uint64_t ext1;
    int16_t filter;
    uint32_t fflags;
    uint64_t ext0, ext2, ext3, udata;
};
static struct delivered_ev g_delivered[MAX_DELIVERED];
static int g_delivered_count;
static int defer_dispatch;
static int allocate_worker_on_dispatch;
static uint64_t timer_ident, timer_earliest_ns, timer_latest_ns;
static unsigned repeating_fires;
static int fail_first_timer_dispatch;
int workq_dispatch_kevent(uint64_t wlh, const struct kevent_qos_s *ev, int nevents, int qos) {
    (void)wlh;
    (void)qos;
    if (defer_dispatch) return 0;
    if (timer_ident) { /* Isolated child running the production timer poller. */
        if (fail_first_timer_dispatch) { fail_first_timer_dispatch = 0; return -1; }
        if (repeating_fires) {
            assert(nevents == 1 && ev->ident == timer_ident && ev->data == 1);
            if (repeating_fires++ == 1) return -1; /* retry spawn failure */
            if (repeating_fires == 4) _exit(clock_ns(CLOCK_MONOTONIC) < timer_earliest_ns);
            return 1;
        }
        uint64_t at = clock_ns(CLOCK_MONOTONIC);
        _exit(!(nevents == 1 && ev->filter == EVFILT_TIMER && ev->ident == timer_ident &&
                ev->flags == EV_ONESHOT && ev->data == 1 && ev->udata == 42 &&
                at >= timer_earliest_ns && (!timer_latest_ns || at <= timer_latest_ns)));
    }
    if (allocate_worker_on_dispatch) assert(ipc_port_allocate_thread() != 0x303);
    for (int i = 0; i < nevents && g_delivered_count < MAX_DELIVERED; i++) {
        g_delivered[g_delivered_count].ident = ev[i].ident;
        g_delivered[g_delivered_count].data = (uint64_t)ev[i].data;
        g_delivered[g_delivered_count].ext1 = ev[i].ext[1];
        g_delivered[g_delivered_count].filter = ev[i].filter;
        g_delivered[g_delivered_count].fflags = ev[i].fflags;
        g_delivered[g_delivered_count].ext0 = ev[i].ext[0];
        g_delivered[g_delivered_count].ext2 = ev[i].ext[2];
        g_delivered[g_delivered_count].ext3 = ev[i].ext[3];
        g_delivered[g_delivered_count].udata = ev[i].udata;
        g_delivered_count++;
    }
    return 1;
}
void workq_lock(void) {}
void workq_unlock(void) {}
int workq_is_wlh_busy(uint64_t wlh) {
    (void)wlh;
    return 0;
}
int workq_set_wlh_busy(uint64_t wlh, int busy) {
    (void)wlh;
    (void)busy;
    return 1;
}

/* ------------------------------------------------------------------ */
/* Small harness.                                                     */
/* ------------------------------------------------------------------ */

static int g_checks;
static int g_failures;
static uint64_t g_wlh = 0x500000000ULL;

static void check(int cond, const char *what) {
    g_checks++;
    if (!cond) {
        g_failures++;
        printf("FAIL: %s\n", what);
    }
}

static void clear_delivered(void) {
    g_delivered_count = 0;
}

/* True when a delivered event matches (ident, data, ext1). Consumes the
 * match so a duplicate delivery is not counted twice. */
static int delivered_take(uint64_t ident, uint64_t data, uint64_t ext1) {
    for (int i = 0; i < g_delivered_count; i++) {
        if (g_delivered[i].ident == ident && g_delivered[i].data == data &&
            g_delivered[i].ext1 == ext1) {
            g_delivered[i] = g_delivered[--g_delivered_count];
            return 1;
        }
    }
    return 0;
}

static int send_plain(mach_port_name_t dest, uint32_t id, uint32_t size) {
    uint8_t buf[256];
    memset(buf, 0, sizeof buf);
    mach_msg_header_t *hdr = (mach_msg_header_t *)buf;
    hdr->msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
    hdr->msgh_size = size;
    hdr->msgh_remote_port = dest;
    hdr->msgh_local_port = 0;
    hdr->msgh_voucher_port = 0;
    hdr->msgh_id = id;
    return ipc_msg(buf, MACH_SEND_MSG, size, 0, 0, 0, 0, NULL, 0);
}

static int drain_one(mach_port_name_t port) {
    uint8_t buf[256];
    memset(buf, 0, sizeof buf);
    ((mach_msg_header_t *)buf)->msgh_size = sizeof buf;
    return ipc_msg(buf, MACH_RCV_MSG, 0, sizeof buf, port, 0, 0, NULL, 0);
}

static int knote_add(uint64_t ident) {
    struct kevent_qos_s ch;
    struct kevent_qos_s ev[1];
    memset(&ch, 0, sizeof ch);
    ch.ident = ident;
    ch.filter = EVFILT_MACHPORT;
    ch.flags = EV_ADD | EV_ENABLE;
    ch.fflags = MACH_RCV_MSG; /* these scenarios check channel message sizes */
    ch.qos = 4;
    /* KEVENT_FLAG_ERROR_EVENTS: a failed attach comes back as one error
     * event with data = errno; success returns 0 events. */
    int n = kevent_apply_changes(g_wlh, &ch, 1, ev, 1, KEVENT_FLAG_ERROR_EVENTS);
    if (n != 0) {
        printf("knote_add ident=0x%llx failed err=%lld\n",
               (unsigned long long)ident, (long long)ev[0].data);
        return -1;
    }
    return 0;
}

static void knote_del(uint64_t ident) {
    struct kevent_qos_s ch;
    memset(&ch, 0, sizeof ch);
    ch.ident = ident;
    ch.filter = EVFILT_MACHPORT;
    ch.flags = EV_DELETE;
    kevent_apply_changes(g_wlh, &ch, 1, NULL, 0, 0);
}

/* ------------------------------------------------------------------ */
/* Fixed scenarios.                                                   */
/* ------------------------------------------------------------------ */

static mach_port_name_t g_member1, g_member2, g_setA, g_setB;

static void setup_world(void) {
    int r;
    r = ipc_port_allocate(0x103, MACH_PORT_RIGHT_RECEIVE, &g_member1);
    assert(r == 0);
    r = ipc_port_allocate(0x103, MACH_PORT_RIGHT_RECEIVE, &g_member2);
    assert(r == 0);
    r = ipc_port_allocate(0x103, MACH_PORT_RIGHT_PORT_SET, &g_setA);
    assert(r == 0);
    r = ipc_port_allocate(0x103, MACH_PORT_RIGHT_PORT_SET, &g_setB);
    assert(r == 0);
    /* Send rights for both members, so plain messages can be sent to them. */
    r = ipc_port_insert_right(0x103, g_member1, g_member1, MACH_MSG_TYPE_MAKE_SEND);
    assert(r == 0);
    r = ipc_port_insert_right(0x103, g_member2, g_member2, MACH_MSG_TYPE_MAKE_SEND);
    assert(r == 0);
    r = ipc_port_insert_member(0x103, g_member1, g_setA);
    assert(r == 0);
    r = ipc_port_insert_member(0x103, g_member2, g_setB);
    assert(r == 0);
}

static void test_set_knote_fires(void) {
    /* Test 1: knote on the set, message to a member. This is the defect:
     * before the fix the set knote never fires. */
    clear_delivered();
    check(knote_add(g_setA) == 0, "t1: register set knote");
    check(send_plain(g_member1, 40231, 36) == 0, "t1: send to member");
    check(g_delivered_count == 1, "t1: exactly one event delivered");
    if (g_delivered_count == 1) {
        check(g_delivered[0].ident == g_setA, "t1: event ident is the set");
        check(g_delivered[0].data == g_setA, "t1: event data is the set");
        check(g_delivered[0].ext1 == 36, "t1: event ext[1] is the message size");
        check(g_delivered[0].filter == EVFILT_MACHPORT, "t1: event filter is MACHPORT");
    }
    check(drain_one(g_member1) == 0, "t1: drain member");
    knote_del(g_setA);
}

static void test_port_knote_still_fires(void) {
    /* Test 2: no regression on the exact-port path. */
    clear_delivered();
    check(knote_add(g_member1) == 0, "t2: register port knote");
    check(send_plain(g_member1, 40231, 36) == 0, "t2: send to member");
    check(g_delivered_count == 1, "t2: exactly one event delivered");
    if (g_delivered_count == 1) {
        check(g_delivered[0].ident == g_member1, "t2: event ident is the port");
        check(g_delivered[0].data == g_member1, "t2: event data is the port");
        check(g_delivered[0].ext1 == 36, "t2: event ext[1] is the message size");
        check(g_delivered[0].fflags == MACH_RCV_TOO_LARGE, "channel still receives the size/retry result");
    }
    check(drain_one(g_member1) == 0, "t2: drain member");
    knote_del(g_member1);
}

static void test_notification_only_source(void) {
    struct kevent_qos_s ch = { .ident = g_member1, .filter = EVFILT_MACHPORT,
        .flags = EV_ADD | EV_ENABLE | EV_DISPATCH, .qos = 4, .udata = 0x1234,
        .ext = {0x1111, 0x2222, 0x3333, 0x4444} };
    /* Notification-only is a different client ABI, including at attach and
     * re-enable. Its handler must still be able to dequeue that same message. */
    check(!send_plain(g_member1, 53, 136), "queue a message before arming a receive source");
    for (unsigned i = 0; i < 2; ++i) {
        clear_delivered();
        check(!kevent_apply_changes(g_wlh, &ch, 1, NULL, 0, 0), "arm notification-only source");
        check(g_delivered_count == 1, "one readiness event");
        if (g_delivered_count == 1) {
            struct delivered_ev *d = &g_delivered[0];
            check(d->ident == g_member1 && d->udata == 0x1234 && d->data == 1, "original source cookie and readiness");
            check(!d->fflags && !d->ext0 && !d->ext1 && !d->ext2 && !d->ext3, "no direct receive status, buffer or size");
        }
        check(ipc_port_peek_size(g_member1) == 136 && !drain_one(g_member1), "receive source owns the queued message");
        if (!i) {
            clear_delivered();
            check(!send_plain(g_member1, 53, 136) && !g_delivered_count, "dispatched source waits for rearm");
            ch.flags = EV_ENABLE;
        }
    }
    knote_del(g_member1);
}

static void test_no_false_positive(void) {
    /* Test 3: a message to a port that is NOT a member of the set must not
     * fire the set knote. */
    clear_delivered();
    check(knote_add(g_setA) == 0, "t3: register set knote");
    check(send_plain(g_member2, 40231, 36) == 0, "t3: send to non-member");
    check(g_delivered_count == 0, "t3: set knote does not fire for non-member");
    check(drain_one(g_member2) == 0, "t3: drain non-member");
    knote_del(g_setA);
}

static void test_attach_time_peek(void) {
    /* Test 4: message queued BEFORE the knote is registered on the set
     * must fire level-triggered at registration (ipc_port_peek_size). */
    check(send_plain(g_member1, 40231, 36) == 0, "t4: send to member first");
    clear_delivered();
    check(knote_add(g_setA) == 0, "t4: register set knote");
    check(g_delivered_count == 1, "t4: set knote fires at attach for queued message");
    if (g_delivered_count == 1) {
        check(g_delivered[0].ident == g_setA, "t4: event ident is the set");
        check(g_delivered[0].ext1 == 36, "t4: event ext[1] is the message size");
    }
    check(drain_one(g_member1) == 0, "t4: drain member");
    knote_del(g_setA);
}

static void test_extract_member(void) {
    /* Test 5: after extracting the member from the set, the set knote
     * must stop firing for it. */
    check(ipc_port_extract_member(0x103, g_member1, g_setA) == 0, "t5: extract member");
    clear_delivered();
    check(knote_add(g_setA) == 0, "t5: register set knote");
    check(send_plain(g_member1, 40231, 36) == 0, "t5: send to ex-member");
    check(g_delivered_count == 0, "t5: set knote does not fire for ex-member");
    check(drain_one(g_member1) == 0, "t5: drain ex-member");
    knote_del(g_setA);
    check(ipc_port_insert_member(0x103, g_member1, g_setA) == 0, "t5: re-insert member");
}

static void test_second_member(void) {
    /* Test 6: a second member added to the set also fires the set knote. */
    check(ipc_port_insert_member(0x103, g_member2, g_setA) == 0, "t6: insert 2nd member");
    clear_delivered();
    check(knote_add(g_setA) == 0, "t6: register set knote");
    check(send_plain(g_member2, 40231, 48) == 0, "t6: send to 2nd member");
    check(g_delivered_count == 1, "t6: exactly one event delivered");
    if (g_delivered_count == 1) {
        check(g_delivered[0].ident == g_setA, "t6: event ident is the set");
        check(g_delivered[0].ext1 == 48, "t6: event ext[1] is the message size");
    }
    check(drain_one(g_member2) == 0, "t6: drain 2nd member");
    knote_del(g_setA);
    check(ipc_port_extract_member(0x103, g_member2, g_setA) == 0, "t6: extract 2nd member");
}

/* ------------------------------------------------------------------ */
/* Fuzz loop: random membership, knotes and sends vs a model.         */
/* ------------------------------------------------------------------ */

static uint32_t g_rng = 0x016016u;
static uint32_t rng_next(void) {
    /* xorshift32, fixed seed: deterministic across runs. */
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 17;
    g_rng ^= g_rng << 5;
    return g_rng;
}

static void fuzz_loop(void) {
    /* Fixed world, reused across iterations: 4 ports, 2 sets. Queues are
     * drained at the end of every iteration, so no iteration starts with a
     * queued message and the attach-time peek never fires mid-fuzz. */
    mach_port_name_t ports[4];
    mach_port_name_t sets[2];
    int r;
    for (int i = 0; i < 4; i++) {
        r = ipc_port_allocate(0x103, MACH_PORT_RIGHT_RECEIVE, &ports[i]);
        assert(r == 0);
        r = ipc_port_insert_right(0x103, ports[i], ports[i], MACH_MSG_TYPE_MAKE_SEND);
        assert(r == 0);
    }
    for (int i = 0; i < 2; i++) {
        r = ipc_port_allocate(0x103, MACH_PORT_RIGHT_PORT_SET, &sets[i]);
        assert(r == 0);
    }

    const int iters = 1000;
    /* Failures from the fixed scenarios above must not cut the fuzz short:
     * break only on a NEW fuzz failure. */
    int base_failures = g_failures;
    int done = 0;
    for (int it = 0; it < iters; it++) {
        /* Random membership: each port in no set, set 0, or set 1. */
        int member_of[4];
        for (int i = 0; i < 4; i++) {
            member_of[i] = (int)(rng_next() % 3) - 1; /* -1, 0, 1 */
            for (int s = 0; s < 2; s++) {
                if (member_of[i] == s) {
                    ipc_port_insert_member(0x103, ports[i], sets[s]);
                } else {
                    ipc_port_extract_member(0x103, ports[i], sets[s]);
                }
            }
        }
        /* Random knotes on ports and sets. */
        uint64_t idents[6];
        int registered[6];
        for (int i = 0; i < 4; i++) idents[i] = ports[i];
        for (int i = 0; i < 2; i++) idents[4 + i] = sets[i];
        for (int i = 0; i < 6; i++) {
            registered[i] = (rng_next() & 1) != 0;
            if (registered[i]) {
                if (knote_add(idents[i]) != 0) registered[i] = 0;
            }
        }
        /* One random send. */
        int dest = (int)(rng_next() % 4);
        uint32_t size = 24 + (rng_next() % 41); /* 24..64 */
        uint32_t id = 40000 + (rng_next() % 1000);
        clear_delivered();
        r = send_plain(ports[dest], id, size);
        if (r != 0) {
            printf("fuzz iter %d: send failed r=%d\n", it, r);
            g_failures++;
            break;
        }
        /* Model: a registered knote fires iff its ident is the destination
         * port, or its ident is a set the destination is a member of. */
        int expected = 0;
        for (int i = 0; i < 6; i++) {
            if (!registered[i]) continue;
            int fires = 0;
            if (idents[i] == ports[dest]) {
                fires = 1;
            } else {
                for (int s = 0; s < 2; s++) {
                    if (idents[i] == sets[s] && member_of[dest] == s) fires = 1;
                }
            }
            if (fires) {
                expected++;
                if (!delivered_take(idents[i], idents[i], size)) {
                    printf("fuzz iter %d: missing event ident=0x%llx dest=0x%llx size=%u\n",
                           it, (unsigned long long)idents[i],
                           (unsigned long long)ports[dest], size);
                    g_failures++;
                }
            }
        }
        if (g_delivered_count != 0) {
            printf("fuzz iter %d: %d unexpected extra events\n", it, g_delivered_count);
            g_failures++;
        }
        if (expected != 0) {
            /* delivered_take consumed the expected events; any leftovers
             * were reported above. */
        }
        r = drain_one(ports[dest]);
        if (r != 0) {
            printf("fuzz iter %d: drain failed r=%d\n", it, r);
            g_failures++;
            break;
        }
        for (int i = 0; i < 6; i++) {
            if (registered[i]) knote_del(idents[i]);
        }
        for (int i = 0; i < 4; i++) {
            for (int s = 0; s < 2; s++) {
                ipc_port_extract_member(0x103, ports[i], sets[s]);
            }
        }
        done = it + 1;
        if (g_failures > base_failures) break;
    }
    printf("fuzz: %d/%d iterations, rng seed 0x016016\n", done, iters);
}

/* A notifyd reply can start a workqueue thread. Allocating that worker's
 * Mach port re-enters IPC, so the enqueue hook must run after ipc_unlock. */
static void test_notifyd_reply_dispatch(void) {
    mach_port_name_t server = ipc_notifyd_port_create();
    mach_port_name_t reply = ipc_mach_reply_port();
    mach_msg_header_t request = {
        .msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE),
        .msgh_remote_port = server, .msgh_local_port = reply,
        .msgh_id = 500, .msgh_size = sizeof(request),
    };
    clear_delivered();
    check(knote_add(reply) == 0, "register notifyd reply port");
    allocate_worker_on_dispatch = 1;
    check(ipc_msg(&request, MACH_SEND_MSG, sizeof(request), 0, 0, 0, 0, NULL, 0) == 0,
          "reply dispatch may allocate a worker port");
    allocate_worker_on_dispatch = 0;
    check(g_delivered_count == 1 && g_delivered[0].ident == reply, "reply notified its receiving port");
    check(drain_one(reply) == 0, "drain notifyd reply");
    knote_del(reply);
}

/* BaseBoard constructs a guarded receive right, extracts MAKE_SEND_ONCE, then
 * asks mach_port_type about the returned name before encoding the action. */
static void test_extract_send_once(void) {
    mach_port_t task = ipc_task_self(), receive = 0, once = 0;
    mach_port_options_t opts = { .flags = MPO_CONTEXT_AS_GUARD | MPO_QLIMIT | MPO_STRICT | MPO_IMMOVABLE_RECEIVE };
    int acquired = 0, type = 0;
    check(ipc_port_construct(task, &opts, 42, &receive) == KERN_SUCCESS, "construct action receiver");
    check(ipc_port_extract_right(task, receive, MACH_MSG_TYPE_MAKE_SEND_ONCE, &once, &acquired) == KERN_SUCCESS,
          "extract action send-once right");
    check(once != receive && acquired == MACH_MSG_TYPE_PORT_SEND_ONCE, "fresh name and received disposition");
    check(ipc_port_type(task, once, &type) == KERN_SUCCESS && type == MACH_PORT_TYPE_SEND_ONCE, "encoder sees send-once");
    check(ipc_port_type(task, receive, &type) == KERN_SUCCESS && type == MACH_PORT_TYPE_RECEIVE, "receiver unchanged");

    mach_port_t output = MACH_PORT_DEAD;
    int disposition = -1;
    check(ipc_port_extract_right(task, once, MACH_MSG_TYPE_MAKE_SEND_ONCE, &output, &disposition) == KERN_INVALID_RIGHT &&
          output == MACH_PORT_DEAD && disposition == -1, "invalid extraction preserves outputs");
    mach_msg_header_t msg = { .msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0),
                              .msgh_size = sizeof(msg), .msgh_remote_port = once, .msgh_id = 42 };
    check(ipc_msg(&msg, MACH_SEND_MSG, sizeof(msg), 0, 0, 0, 0, NULL, 0) == MACH_MSG_SUCCESS, "send completion");
    check(ipc_port_type(task, once, &type) == KERN_INVALID_NAME, "send consumed the extracted name");
    struct { mach_msg_header_t header; uint32_t trailer[2]; } reply;
    check(ipc_msg(&reply, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(reply), receive, 0, 0, NULL, 0) == MACH_MSG_SUCCESS &&
          reply.header.msgh_id == 42, "completion arrived on the original receiver");
    check(ipc_port_destruct(task, receive, 0, 42) == KERN_SUCCESS, "destruct action receiver");
}

/* The server sends its XPC reply using the send-once name copied out of the
 * request. The client's EVFILT_MACHPORT is armed on its original receive name. */
static void test_async_reply_knote(void) {
    mach_port_name_t receive = ipc_mach_reply_port();
    mach_msg_header_t request = {
        .msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE),
        .msgh_size = sizeof(request), .msgh_remote_port = g_member1,
        .msgh_local_port = receive, .msgh_id = 0x10000000,
    };
    check(ipc_msg(&request, MACH_SEND_MSG, sizeof(request), 0, 0, 0, 0, NULL, 0) == MACH_MSG_SUCCESS,
          "send request with reply right");
    struct { mach_msg_header_t h; uint8_t body[80], trailer[8]; } msg = {0};
    check(ipc_msg(&msg, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(msg), g_member1, 0, 0, NULL, 0) == MACH_MSG_SUCCESS,
          "receive request on server");
    mach_port_name_t once = msg.h.msgh_remote_port;
    check(once && once != receive && MACH_MSGH_BITS_REMOTE(msg.h.msgh_bits) == MACH_MSG_TYPE_PORT_SEND_ONCE,
          "server has separate send-once alias");
    clear_delivered();
    check(knote_add(receive) == 0, "arm receive knote before server responds");
    msg.h = (mach_msg_header_t){ .msgh_bits = MACH_MSG_TYPE_MOVE_SEND_ONCE, .msgh_size = 104,
                                 .msgh_remote_port = once, .msgh_id = 0x20000000 };
    check(ipc_msg(&msg, MACH_SEND_MSG, msg.h.msgh_size, 0, 0, 0, 0, NULL, 0) == MACH_MSG_SUCCESS,
          "enqueue 104-byte reply");
    int type;
    check(ipc_port_type(ipc_task_self(), once, &type) == KERN_INVALID_NAME, "reply consumed its alias");
    check(g_delivered_count == 1 && delivered_take(receive, receive, 104), "reply wakes the client's receive knote");
    check(ipc_msg(&msg, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(msg), receive, 0, 0, NULL, 0) == MACH_MSG_SUCCESS &&
          msg.h.msgh_id == 0x20000000 && msg.h.msgh_local_port == receive, "dequeue reply on notified name");
    knote_del(receive);
    check(ipc_port_destroy(ipc_task_self(), receive) == KERN_SUCCESS, "destroy reply receiver");
}

/* A busy worker leaves the event pending. The synchronous drain and park
 * paths must retain the same one-shot registration, then retire it exactly
 * once. A second cookie and a non-specific note may coexist on this port. */
static void test_dispatch2_return(int park) {
    mach_port_t task = ipc_task_self(), port;
    assert(!ipc_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &port));
    assert(!ipc_port_insert_right(task, port, port, MACH_MSG_TYPE_MAKE_SEND));
    uint16_t mode = EV_DISPATCH2 | EV_ONESHOT;
    struct kevent_qos_s note = { .ident=port, .filter=EVFILT_MACHPORT, .flags=mode | EV_ADD | EV_ENABLE,
        .udata=0xa, .fflags=MACH_RCV_MSG, .qos=4 }, other = note, plain = note, ev;
    other.udata = 0xb; other.flags = EV_DISPATCH2 | EV_ADD | EV_DISABLE;
    plain.flags = EV_ADD | EV_DISABLE; /* same ident AND same udata as note, different key space */
    defer_dispatch = 1;
    assert(!kevent_apply_changes(g_wlh, &note, 1, &ev, 1, KEVENT_FLAG_ERROR_EVENTS));
    assert(!kevent_apply_changes(g_wlh, &other, 1, &ev, 1, KEVENT_FLAG_ERROR_EVENTS));
    assert(!kevent_apply_changes(g_wlh, &plain, 1, &ev, 1, KEVENT_FLAG_ERROR_EVENTS));
    assert(!send_plain(port, 0x20000000, 96));
    uint64_t wlh = 0; int qos = 0;
    int n = park ? kevent_get_next_ready(&wlh, &ev, 1, &qos) : kevent_apply_changes(g_wlh, NULL, 0, &ev, 1, 0);
    check(n == 1 && (!park || wlh == g_wlh) && ev.flags == mode && ev.udata == note.udata &&
          ev.fflags == MACH_RCV_TOO_LARGE && ev.ext[1] == 96, "busy worker delivers keyed one-shot reply");
    assert(!drain_one(port));
    note.flags = mode | EV_ENABLE; /* a one-shot is already in deferred delete after delivery */
    assert(!kevent_apply_changes(g_wlh, &note, 1, &ev, 1, KEVENT_FLAG_ERROR_EVENTS));
    n = park ? kevent_get_next_ready(&wlh, &ev, 1, &qos) : kevent_apply_changes(g_wlh, NULL, 0, &ev, 1, 0);
    check(n == 1 && ev.ident == port && ev.udata == note.udata && ev.flags == (mode | EV_DELETE) &&
          ev.data == 0 && ev.fflags == 0 && !ev.ext[0] && !ev.ext[1] && !ev.ext[2] && !ev.ext[3],
          "re-enable delivers one terminal acknowledgement without a Mach payload");
    note.flags = mode | EV_ENABLE | EV_DELETE;
    check(kevent_apply_changes(g_wlh, &note, 1, &ev, 1, KEVENT_FLAG_ERROR_EVENTS) == 1 &&
          ev.data == 2 && ev.flags == (note.flags | EV_ERROR), "removed cookie cannot delete either sibling");
    other.flags = EV_DISPATCH2 | EV_DELETE;
    check(kevent_apply_changes(g_wlh, &other, 1, &ev, 1, KEVENT_FLAG_ERROR_EVENTS) == 1 &&
          ev.data == 36, "disabled sibling defers its own delete");
    other.flags |= EV_ENABLE;
    check(!kevent_apply_changes(g_wlh, &other, 1, &ev, 1, KEVENT_FLAG_ERROR_EVENTS), "atomic delete drops sibling");
    plain.flags = EV_DELETE;
    check(!kevent_apply_changes(g_wlh, &plain, 1, &ev, 1, KEVENT_FLAG_ERROR_EVENTS), "non-specific note survives keyed deletes");
    check(!kevent_apply_changes(g_wlh, NULL, 0, &ev, 1, 0), "no duplicate terminal event");
    defer_dispatch = 0;
    assert(!ipc_port_destroy(task, port));
}

/* A main-queue wakeup and a mode's mk_timer are separate members. Refresh
 * the wakeup after each receive as a busy main queue can do. The timer
 * must get its turn without having to empty the other member's queue. */
static void test_runloop_timer(void) {
    mach_port_t task = ipc_task_self(), timer = ipc_mk_timer_create();
    assert(timer > g_member1 && ipc_port_insert_member(task, timer, g_setA) == KERN_SUCCESS);
    struct { mach_msg_header_t h; uint8_t body[128]; } msg;
    const unsigned options = MACH_RCV_MSG | MACH_RCV_TIMEOUT | MACH_RCV_LARGE;
    check(send_plain(g_member1, 78, 36) == 0, "queue main port wakeup");
    check(ipc_mk_timer_arm(timer, 0) == KERN_SUCCESS, "arm immediately due timer");
    clear_delivered();
    check(knote_add(g_setA) == 0, "watch mode port set");
    int got_timer = 0, got_main = 0;
    for (int turn = 0; turn < 2; turn++) {
        check(ipc_msg(&msg, options, 0, sizeof msg.h, g_setA, 0, 0, NULL, 0) == MACH_RCV_TOO_LARGE,
              "short receive with MACH_RCV_LARGE leaves the next message queued");
        uint32_t next_size = ipc_port_peek_size(g_setA);
        check(ipc_msg(&msg, options, 0, sizeof msg, g_setA, 0, 0, NULL, 0) == 0, "service ready member");
        check(next_size == msg.h.msgh_size, "peek and receive select the same member");
        if (msg.h.msgh_local_port == timer && msg.h.msgh_id == 0) {
            got_timer++;
            check(delivered_take(g_setA, g_setA, next_size), "timer expiry notifies port-set knote");
        }
        if (msg.h.msgh_local_port == g_member1 && msg.h.msgh_id == 78) {
            got_main++;
            check(send_plain(g_member1, 78, 36) == 0, "requeue main port wakeup");
        }
    }
    check(got_timer == 1 && got_main == 1, "busy member cannot starve an expired timer");
    knote_del(g_setA);
    while (ipc_msg(&msg, options, 0, sizeof msg, g_setA, 0, 0, NULL, 0) == 0) {}

    uint64_t deadline = _mach_absolute_time() + 350 * 24000;
    check(ipc_mk_timer_arm_leeway(timer, 1, deadline, 0) == KERN_SUCCESS, "arm 350 ms gesture timer");
    check(ipc_msg(&msg, options, 0, sizeof msg, g_setA, 1500, 0, NULL, 0) == 0 &&
          msg.h.msgh_local_port == timer && msg.h.msgh_id == 0 && _mach_absolute_time() >= deadline,
          "sleeping mode wakes at tick deadline without sends");
    check(ipc_msg(&msg, options, 0, sizeof msg, g_setA, 0, 0, NULL, 0) == MACH_RCV_TIMED_OUT,
          "one expiry per arm");
    check(ipc_mk_timer_arm(timer, _mach_absolute_time()) == KERN_SUCCESS, "rearm at current tick");
    check(ipc_msg(&msg, options, 0, sizeof msg, timer, 0, 0, NULL, 0) == 0 &&
          msg.h.msgh_local_port == timer, "direct nonblocking receive fires already-due timer");
    check(ipc_mk_timer_arm(timer, _mach_absolute_time() + 500 * 24000) == KERN_SUCCESS &&
          ipc_mk_timer_cancel(timer, NULL) == KERN_SUCCESS, "cancel a pending 500 ms gesture timer");
    check(ipc_msg(&msg, options, 0, sizeof msg, g_setA, 550, 0, NULL, 0) == MACH_RCV_TIMED_OUT,
          "cancelled timer does not wake its mode");
    /* XNU mk_timer_cancel reports the armed deadline, then 0 once idle. */
    uint64_t armed_at = _mach_absolute_time() + 700 * 24000, cancelled = 1;
    check(ipc_mk_timer_arm(timer, armed_at) == KERN_SUCCESS &&
          ipc_mk_timer_cancel(timer, &cancelled) == KERN_SUCCESS && cancelled == armed_at,
          "cancel returns the armed deadline");
    check(ipc_mk_timer_cancel(timer, &cancelled) == KERN_SUCCESS && cancelled == 0,
          "cancel of an idle timer returns 0");
    check(ipc_mk_timer_destroy(timer) == KERN_SUCCESS, "destroy timer");
}

/* Match 23G90 libdispatch's one-shot manager changes. Run the epoll loop
 * itself in a child; delivery exits through the workqueue stub above. */
static void *enable_timer(void *arg) {
    (void)arg;
    usleep(40000); /* let the poller enter epoll with only a disabled timer */
    struct kevent_qos_s ch = {.ident = timer_ident, .filter = EVFILT_TIMER, .flags = EV_ENABLE};
    assert(!kevent_apply_changes(DISPATCH_WLH_ANON, &ch, 1, NULL, 0, 0));
    return NULL;
}

/* Device sleep after the arm: continuous time jumps, absolute time does not.
 * On a phone the poller's CLOCK_BOOTTIME timerfd wakes it on resume; here an
 * EV_ENABLE of the same knote stands in for that wakeup. */
static unsigned suspend_after_ms;
static void *suspend_after_arm(void *arg) {
    (void)arg;
    usleep(suspend_after_ms * 1000);
    __atomic_add_fetch(&test_suspend_ticks, 5 * UINT64_C(24000000), __ATOMIC_RELAXED);
    struct kevent_qos_s ch = {.ident = timer_ident, .filter = EVFILT_TIMER, .flags = EV_ENABLE};
    assert(!kevent_apply_changes(DISPATCH_WLH_ANON, &ch, 1, NULL, 0, 0));
    return NULL;
}

static void test_dispatch_timer(unsigned bucket, unsigned fflags, unsigned delay_ms) {
    pid_t child = fork();
    assert(child >= 0);
    if (child == 0) {
        alarm(3);
        timer_ident = UINT64_C(0xffffffffffffff00) | bucket;
        timer_earliest_ns = clock_ns(CLOCK_MONOTONIC) + delay_ms * UINT64_C(1000000);
        uint64_t deadline = delay_ms; /* default unit for a relative timer */
        if (fflags & 0x100) {
            uint64_t now = (fflags & 0x80) ? _mach_continuous_time() : _mach_absolute_time();
            deadline = now + delay_ms * 24000;
        }
        else if (fflags & 0x08) deadline = clock_ns(CLOCK_REALTIME) + delay_ms * UINT64_C(1000000);
        struct kevent_qos_s ch = { .ident = timer_ident, .filter = EVFILT_TIMER,
            .flags = EV_ADD | EV_ENABLE | EV_ONESHOT, .fflags = fflags, .data = deadline, .udata = 42 };
        if (bucket == 43) {
            repeating_fires = 1;
            ch.flags &= ~EV_ONESHOT;
            timer_earliest_ns += delay_ms * UINT64_C(1000000); /* second full period */
        }
        if (bucket == 42) {
            ch.flags = EV_ADD | EV_DISABLE | EV_ONESHOT;
            fail_first_timer_dispatch = 1;
        }
        assert(kevent_apply_changes(DISPATCH_WLH_ANON, &ch, 1, NULL, 0, 0) == 0);
        struct kevent_qos_s bad = ch, receipt;
        bad.fflags |= 0x03; /* NOTE_SECONDS | NOTE_USECONDS; reject without losing the valid arm */
        assert(kevent_apply_changes(DISPATCH_WLH_ANON, &bad, 1, &receipt, 1, KEVENT_FLAG_ERROR_EVENTS) == 1);
        assert((receipt.flags & EV_ERROR) && receipt.data == 22);
        if (bucket == 42) {
            pthread_t t;
            assert(!pthread_create(&t, NULL, enable_timer, NULL));
        }
        if (suspend_after_ms) {
            /* A continuous deadline is due once 5 s of sleep pass; an
             * absolute one still waits for its full uptime delay. */
            if (fflags & 0x80) {
                timer_earliest_ns = clock_ns(CLOCK_MONOTONIC) + suspend_after_ms * UINT64_C(1000000);
                timer_latest_ns = timer_earliest_ns + 1000 * UINT64_C(1000000);
            }
            pthread_t t;
            assert(!pthread_create(&t, NULL, suspend_after_arm, NULL));
        }
        extern void poller_thread_main(void);
        poller_thread_main();
        _exit(2);
    }
    int status;
    assert(waitpid(child, &status, 0) == child);
    if (test_suspend_ticks || suspend_after_ms)
        printf("timer flags=0x%x delay_ms=%u suspend_after_ms=%u: %s\n", fflags, delay_ms, suspend_after_ms,
               WIFSIGNALED(status) && WTERMSIG(status) == SIGALRM ? "3 s timeout" :
               WIFEXITED(status) && WEXITSTATUS(status) == 0 ? "delivered" : "unexpected result");
    check(WIFEXITED(status) && WEXITSTATUS(status) == 0, "dispatch timer wakes using the requested clock");
}

/* BSD kqueue (timerfd) path: continuous Mach deadlines and intervals are
 * measured on the continuous clock, ten seconds ahead of absolute time. */
struct bsd_kevent { uint64_t ident; int16_t filter; uint16_t flags; uint32_t fflags; int64_t data; uint64_t udata; };
extern int lsk_kevent_kq(int kq, const void *changelist, int nchanges,
                         void *eventlist, int nevents, const void *timeout);
extern long kevent_close_fd(int fd);
static void test_fd_continuous_timer(void) {
    static const struct { uint32_t fflags; const char *what; } cases[] = {
        {0x188, "continuous Mach deadline fires on the kqueue fd path"},
        {0x080, "continuous ms interval fires on the kqueue fd path"},
    };
    test_suspend_ticks = 10 * UINT64_C(24000000);
    for (unsigned i = 0; i < 2; i++) {
        int kq = epoll_create1(EPOLL_CLOEXEC);
        assert(kq >= 0);
        struct bsd_kevent ch = {.ident = 200 + i, .filter = EVFILT_TIMER,
                                .flags = EV_ADD | EV_ENABLE | EV_ONESHOT, .fflags = cases[i].fflags,
                                .data = 20}, ev = {0};
        if (cases[i].fflags & 0x100) ch.data = (int64_t)(_mach_continuous_time() + 20 * 24000);
        struct { int64_t s, ns; } wait = {1, 0};
        uint64_t start = clock_ns(CLOCK_MONOTONIC);
        int n = lsk_kevent_kq(kq, &ch, 1, &ev, 1, &wait);
        uint64_t took = clock_ns(CLOCK_MONOTONIC) - start;
        check(n == 1 && ev.ident == 200 + i && took >= 15000000 && took < 500000000, cases[i].what);
        kevent_close_fd(kq);
    }
    test_suspend_ticks = 0;
}

/* 092 #2/#3: a member at a sparse high explicit name is found by the bounded
 * port-set scans; re-arming an armed timer earlier still wakes a sleeping set
 * receive, and postponing it delivers once at the later deadline. */
struct pset_rcv_arg {
    mach_port_name_t set;
    uint32_t timeout_ms;
    int ret;
    mach_port_name_t local;
    uint64_t done;
};

static void *pset_rcv_main(void *p) {
    struct pset_rcv_arg *a = p;
    struct { mach_msg_header_t h; uint8_t body[128]; } msg;
    a->ret = ipc_msg(&msg, MACH_RCV_MSG | MACH_RCV_TIMEOUT | MACH_RCV_LARGE, 0, sizeof msg,
                     a->set, a->timeout_ms, 0, NULL, 0);
    a->local = msg.h.msgh_local_port;
    a->done = _mach_absolute_time();
    return NULL;
}

static void test_sparse_member_and_timer_rearm(void) {
    mach_port_t task = ipc_task_self();
    mach_port_name_t set = 0, hi = (2001u << 8) | 3;
    struct { mach_msg_header_t h; uint8_t body[128]; } msg;
    const unsigned options = MACH_RCV_MSG | MACH_RCV_TIMEOUT | MACH_RCV_LARGE;
    check(ipc_port_allocate(task, MACH_PORT_RIGHT_PORT_SET, &set) == 0, "allocate sparse test set");
    check(ipc_port_allocate_name(task, MACH_PORT_RIGHT_RECEIVE, hi) == 0, "allocate high explicit name");
    check(ipc_port_insert_right(task, hi, hi, MACH_MSG_TYPE_MAKE_SEND) == 0, "send right on high name");
    check(ipc_port_insert_member(task, hi, set) == 0, "high name joins set");
    check(send_plain(hi, 91, 36) == 0, "send to high member");
    check(ipc_msg(&msg, options, 0, sizeof msg, set, 0, 0, NULL, 0) == 0 &&
          msg.h.msgh_local_port == hi && msg.h.msgh_id == 91, "set receive finds sparse high member");
    check(ipc_msg(&msg, options, 0, sizeof msg, set, 0, 0, NULL, 0) == MACH_RCV_TIMED_OUT,
          "sparse set is empty after one receive");

    mach_port_name_t timer = ipc_mk_timer_create();
    check(timer && ipc_port_insert_member(task, timer, set) == KERN_SUCCESS, "timer joins sparse set");

    /* Advance: a receiver sleeping toward a 1 s deadline must see an earlier rearm. */
    uint64_t start = _mach_absolute_time();
    check(ipc_mk_timer_arm(timer, start + 1000 * 24000) == KERN_SUCCESS, "arm 1 s timer");
    struct pset_rcv_arg a = { .set = set, .timeout_ms = 1500 };
    pthread_t th;
    assert(pthread_create(&th, NULL, pset_rcv_main, &a) == 0);
    usleep(30000);
    uint64_t early = _mach_absolute_time() + 20 * 24000;
    check(ipc_mk_timer_arm(timer, early) == KERN_SUCCESS, "advance armed timer to +20 ms");
    pthread_join(th, NULL);
    check(a.ret == 0 && a.local == timer && a.done >= early && a.done - start < 600 * 24000,
          "earlier rearm wakes the sleeping set receive");

    /* Postpone: no early delivery, one delivery at the later deadline. */
    uint64_t first = _mach_absolute_time() + 30 * 24000, later = first + 150 * 24000;
    check(ipc_mk_timer_arm(timer, first) == KERN_SUCCESS, "arm +30 ms");
    struct pset_rcv_arg b = { .set = set, .timeout_ms = 1000 };
    assert(pthread_create(&th, NULL, pset_rcv_main, &b) == 0);
    usleep(5000);
    check(ipc_mk_timer_arm(timer, later) == KERN_SUCCESS, "postpone armed timer by 150 ms");
    check(ipc_mk_timer_arm(timer, later) == KERN_SUCCESS, "same-deadline rearm");
    pthread_join(th, NULL);
    check(b.ret == 0 && b.local == timer && b.done >= later, "postponed timer fires at the later deadline");
    check(ipc_msg(&msg, options, 0, sizeof msg, set, 0, 0, NULL, 0) == MACH_RCV_TIMED_OUT,
          "postponed timer fires once");

    check(ipc_mk_timer_destroy(timer) == KERN_SUCCESS, "destroy sparse-set timer");
    check(ipc_port_destroy(task, hi) == KERN_SUCCESS, "destroy high member");
    check(ipc_port_destroy(task, set) == KERN_SUCCESS, "destroy sparse set");
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "--suspend-probe")) {
        setup_world();
        /* Ten seconds spent asleep before either arm. Both deadlines are
         * just 20 ms ahead of their respective clocks; no real suspend. */
        test_suspend_ticks = 10 * UINT64_C(24000000);
        test_dispatch_timer(0, 0x118, 20);
        test_dispatch_timer(3, 0x198, 20);
        /* Sleep during the arm: a 2.5 s continuous timer is due at once. */
        suspend_after_ms = 40;
        test_dispatch_timer(3, 0x198, 2500);
        test_dispatch_timer(0, 0x118, 300);
        suspend_after_ms = 0;
        return g_failures ? 1 : 0;
    }
    if (argc != 1) {
        fprintf(stderr, "usage: %s [--suspend-probe]\n", argv[0]);
        return 2;
    }
    setup_world();
    test_set_knote_fires();
    test_port_knote_still_fires();
    test_notification_only_source();
    test_no_false_positive();
    test_attach_time_peek();
    test_extract_member();
    test_second_member();
    test_notifyd_reply_dispatch();
    test_extract_send_once();
    test_async_reply_knote();
    test_dispatch2_return(0);
    test_dispatch2_return(1);
    test_runloop_timer();
    test_sparse_member_and_timer_rearm();
    test_fd_continuous_timer();
    test_dispatch_timer(0, 0x118, 0);   /* absolute Mach ticks */
    test_dispatch_timer(3, 0x198, 350); /* continuous Mach ticks */
    test_dispatch_timer(6, 0x9c, 350);  /* absolute wall-clock nanoseconds */
    test_dispatch_timer(42, 0, 20);     /* ordinary relative milliseconds, arbitrary ident */
    test_dispatch_timer(43, 0, 50);     /* repeated delivery advances the deadline */
    test_dispatch_timer(42, 0x198, 20); /* continuous deadline armed disabled, then enabled */
    test_dispatch_timer(43, 0x80, 50);  /* repeating continuous interval */
    suspend_after_ms = 40;              /* device sleep after the arm */
    test_dispatch_timer(3, 0x198, 2500);
    test_dispatch_timer(0, 0x118, 300);
    suspend_after_ms = 0;
    fuzz_loop();
    /* 024 lane 08: the ipc lazy arm fires exactly once, at the 50th
     * MACH_SEND_MSG send, and arms both snapshot_init and
     * carender_init. The fuzz loop alone sends 1000 messages. */
    check(g_snapshot_inits == 1, "snapshot_init armed exactly once");
    check(g_carender_inits == 1, "carender_init armed exactly once");
    printf("kevent_pset_test: %d checks, %d failures\n", g_checks, g_failures);
    if (g_failures == 0) {
        printf("PASS kevent_pset_test\n");
        return 0;
    }
    printf("FAIL kevent_pset_test\n");
    return 1;
}
