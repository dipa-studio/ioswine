/* ipc_review_test: correctness review of the Mach IPC + kevent emulation.
 *
 * Links the REAL ipc.c + kevent.c (host build, -DKEVENT_HOST_TEST=1, like
 * runloop_wake_secondary_test). Each R* scenario encodes one documented
 * XNU behaviour that libdispatch / CFRunLoop / libxpc / libnotify rely on,
 * and FAILS on a tree that deviates from it.
 *
 *   R1 notifyd post -> EVFILT_MACHPORT knote on the client's notify port
 *      (libnotify notify_register_dispatch uses a MACH_RECV source on its
 *      common port; XNU fires the knote on every enqueue).
 *   R2 a deferred enqueue hook that runs late reports a stale (smaller)
 *      size; 23G90 libdispatch then receives with exactly ext[1] + 68 and no
 *      MACH_RCV_LARGE, so the real (bigger) head message is destroyed.
 *   R3 kobject reply to a MOVE_SEND_ONCE reply right: the reply lands on the
 *      receive port, so a knote there must fire and the send-once name must
 *      be consumed.
 *   R4 mach_port_request_notification(DEAD_NAME, sync=1) on a dead name
 *      delivers an immediate dead-name notification (XNU
 *      ipc_right_request_alloc "immediate"); libdispatch suppresses errors.
 *   R5 mach_port_request_notification(SEND_POSSIBLE, sync) on a non-full
 *      port delivers an immediate send-possible notification.
 *   R6 qlimit-1 wakeup ports (CFRunLoop _wakeUpPort, libdispatch main-queue
 *      port) coalesce: MACH_SEND_TIMEOUT 0 sends to a full port return
 *      MACH_SEND_TIMED_OUT and queue nothing.
 *   M  randomized interleaving model check: sends of random sizes, deferred
 *      hooks fired in random order and at random times, a libdispatch-like
 *      worker that drains via the TOO_LARGE path and re-enables its
 *      EV_DISPATCH knote. Invariants: no message lost, per-port FIFO, and
 *      no message stranded behind an enabled idle knote at quiescence.
 *   P  (informational) thundering-herd cost: ping-pong latency with idle
 *      receivers parked on other port sets.
 */
#define _GNU_SOURCE
#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "workq.h"
#include "ipc.h"

/* ------------------------------------------------------------------ */
/* Stubs (same shape as runloop_wake_secondary_test).                  */
/* ------------------------------------------------------------------ */
static uint64_t clock_ns(void) {
    struct timespec ts;
    assert(clock_gettime(CLOCK_MONOTONIC, &ts) == 0);
    return (uint64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}
uint64_t _mach_absolute_time(void) { return UINT64_C(2000000000000000000) + clock_ns() / 125 * 3; }
int _mach_timebase_info(void *info) {
    uint32_t *p = (uint32_t *)info;
    p[0] = 125;
    p[1] = 3;
    return 0;
}
uint32_t _mach_thread_self(void) { return 0x303; }
int _mach_vm_allocate(uint32_t target, uint64_t *address, uint64_t size, int flags) {
    (void)target; (void)flags;
    void *p = malloc(size ? size : 1);
    if (!p) return 6;
    *address = (uint64_t)p;
    return 0;
}
int _mach_vm_deallocate(uint32_t target, uint64_t address, uint64_t size) {
    (void)target; (void)size;
    free((void *)address);
    return 0;
}
void snapshot_init(void) {}
void carender_init(void) {}
#define NO_SERVICE(fn)                                                              \
    int fn(const mach_msg_header_t *hdr, uint32_t send_size, uint8_t *reply_buf,   \
           uint32_t max_reply_size, uint32_t *out_reply_size) {                     \
        (void)hdr; (void)send_size; (void)reply_buf; (void)max_reply_size;          \
        (void)out_reply_size;                                                       \
        return 0;                                                                   \
    }
NO_SERVICE(launchd_process_msg)
NO_SERVICE(bks_display_process_msg)
NO_SERVICE(svchost_process_msg)
NO_SERVICE(iokit_process_msg)
NO_SERVICE(hidsys_process_msg)
NO_SERVICE(notifyd_process_msg)
int hidsys_is_enabled(void) { return 0; }
void fakeboard_note_w00t(uint32_t service_port, uint32_t endpoint) { (void)service_port; (void)endpoint; }
int fakeboard_next_callout(uint8_t *buf, uint32_t cap, uint32_t *out_len, uint32_t *out_msgh_id) {
    (void)buf; (void)cap; (void)out_len; (void)out_msgh_id;
    return 0;
}
void set_errno(int err) { (void)err; }

/* Workqueue stub: every dispatch is accepted by a (virtual) worker. The
 * events are queued here; the test plays the worker. */
#define EVQ_MAX 4096
static pthread_mutex_t g_ev_lock = PTHREAD_MUTEX_INITIALIZER;
static struct kevent_qos_s g_evq[EVQ_MAX];
static int g_evq_n;
int workq_dispatch_kevent(uint64_t wlh, const struct kevent_qos_s *ev, int nevents, int qos) {
    (void)wlh; (void)qos;
    pthread_mutex_lock(&g_ev_lock);
    for (int i = 0; i < nevents && g_evq_n < EVQ_MAX; i++) g_evq[g_evq_n++] = ev[i];
    pthread_mutex_unlock(&g_ev_lock);
    return 1;
}
void workq_lock(void) {}
void workq_unlock(void) {}
int workq_is_wlh_busy(uint64_t wlh) { (void)wlh; return 0; }
int workq_set_wlh_busy(uint64_t wlh, int busy) { (void)wlh; (void)busy; return 1; }

extern void kevent_machport_notify(uint32_t port, uint32_t msg_size);
extern void kevent_init(void);

/* ------------------------------------------------------------------ */
/* Harness.                                                           */
/* ------------------------------------------------------------------ */
#define TASK 0x103
#define WLH  0x5151000ull
#define NOTIFY_SEND_POSSIBLE 0102
/* 23G90 __dispatch_kevent_mach_msg_drain retry: RCV_MSG | LARGE_IDENTITY |
 * RCV_TIMEOUT | VOUCHER | trailer AV (68 bytes); no MACH_RCV_LARGE. */
#define DISPATCH_DRAIN_OPTS 0x0700090au
#define DISPATCH_TRAILER 68u

static int g_checks, g_failures, g_strict, g_gaps;
/* Known, documented deviations that are not fixed yet (the Mach IPC tests 8):
 * reported as GAP, and only fail the run with --strict. */
static int gap(int cond, const char *what) {
    if (g_strict) {
        g_checks++;
        if (!cond) { g_failures++; printf("FAIL: %s\n", what); }
    } else if (!cond) {
        g_gaps++;
        printf("GAP: %s\n", what);
    }
    return cond;
}
static int check(int cond, const char *what) {
    g_checks++;
    if (!cond) {
        g_failures++;
        printf("FAIL: %s\n", what);
    }
    return cond;
}

static void evq_reset(void) {
    pthread_mutex_lock(&g_ev_lock);
    g_evq_n = 0;
    pthread_mutex_unlock(&g_ev_lock);
}
static int evq_pop(struct kevent_qos_s *out) {
    int ok = 0;
    pthread_mutex_lock(&g_ev_lock);
    if (g_evq_n) {
        *out = g_evq[0];
        memmove(g_evq, g_evq + 1, (size_t)(g_evq_n - 1) * sizeof g_evq[0]);
        g_evq_n--;
        ok = 1;
    }
    pthread_mutex_unlock(&g_ev_lock);
    return ok;
}
static int evq_count_ident(uint64_t ident) {
    int n = 0;
    pthread_mutex_lock(&g_ev_lock);
    for (int i = 0; i < g_evq_n; i++) n += g_evq[i].ident == ident;
    pthread_mutex_unlock(&g_ev_lock);
    return n;
}

/* Enqueue hook in the middle: pass-through, or record for later (models a
 * hook that ipc_drain_pending_hooks_and_unlock fires after other threads
 * already moved on: the drain runs hooks with no lock held). */
#define HQ_MAX 8192
static int g_hook_defer;
static volatile mach_port_name_t g_slow_port;
static struct { uint32_t name, size; } g_hq[HQ_MAX];
static int g_hq_n;
static void rec_hook(mach_port_name_t name, uint32_t size) {
    if (name && name == g_slow_port) usleep(300 * 1000); /* a slow hook (worker spawn, kq_lock wait) */
    if (!__atomic_load_n(&g_hook_defer, __ATOMIC_ACQUIRE)) {
        kevent_machport_notify(name, size);
        return;
    }
    if (g_hq_n < HQ_MAX) {
        g_hq[g_hq_n].name = name;
        g_hq[g_hq_n].size = size;
        g_hq_n++;
    }
}
static void hq_fire(int idx) {
    uint32_t n = g_hq[idx].name, s = g_hq[idx].size;
    memmove(g_hq + idx, g_hq + idx + 1, (size_t)(g_hq_n - idx - 1) * sizeof g_hq[0]);
    g_hq_n--;
    kevent_machport_notify(n, s);
}

static void harness_init(void) {
    ipc_init();
    kevent_init();
    ipc_set_enqueue_hook(rec_hook);
}

static mach_port_name_t new_port(void) {
    mach_port_name_t p = 0;
    assert(ipc_port_allocate(TASK, MACH_PORT_RIGHT_RECEIVE, &p) == 0);
    return p;
}

/* A libdispatch channel knote: EV_DISPATCH2, direct receive requested. */
static int knote_add(mach_port_name_t port, uint32_t fflags, uint64_t udata) {
    struct kevent_qos_s ch, ev;
    memset(&ch, 0, sizeof ch);
    ch.ident = port;
    ch.filter = EVFILT_MACHPORT;
    ch.flags = EV_ADD | EV_ENABLE | EV_DISPATCH2;
    ch.fflags = fflags;
    ch.qos = 4;
    ch.udata = udata;
    ch.ext[0] = 0x7000000; /* receive buffer (never written by the emulation) */
    ch.ext[1] = 0x4000;    /* its size */
    return kevent_apply_changes(WLH, &ch, 1, &ev, 1, KEVENT_FLAG_ERROR_EVENTS);
}
static void knote_enable(mach_port_name_t port, uint64_t udata) {
    struct kevent_qos_s ch, ev;
    memset(&ch, 0, sizeof ch);
    ch.ident = port;
    ch.filter = EVFILT_MACHPORT;
    ch.flags = EV_ENABLE | EV_DISPATCH2;
    ch.udata = udata;
    kevent_apply_changes(WLH, &ch, 1, &ev, 1, KEVENT_FLAG_ERROR_EVENTS);
}
static void knote_del(mach_port_name_t port, uint64_t udata) {
    struct kevent_qos_s ch, ev;
    memset(&ch, 0, sizeof ch);
    ch.ident = port;
    ch.filter = EVFILT_MACHPORT;
    ch.flags = EV_DELETE | EV_ENABLE | EV_DISPATCH2;
    ch.udata = udata;
    kevent_apply_changes(WLH, &ch, 1, &ev, 1, KEVENT_FLAG_ERROR_EVENTS);
}

/* Send a message of `size` bytes (>= 28) whose body starts with `tag`. */
static int send_sized(mach_port_name_t dest, uint32_t size, uint32_t tag, uint64_t option, uint32_t timeout) {
    static uint8_t buf[8192];
    assert(size >= 28 && size <= sizeof buf && !(size & 3));
    memset(buf, 0, size);
    mach_msg_header_t *h = (mach_msg_header_t *)buf;
    h->msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MAKE_SEND, 0);
    h->msgh_size = size;
    h->msgh_remote_port = dest;
    h->msgh_id = 0x1000;
    memcpy(buf + 24, &tag, 4);
    return ipc_msg(buf, MACH_SEND_MSG | option, size, 0, 0, timeout, 0, NULL, 0);
}

static uint32_t queued(mach_port_name_t port) {
    mach_port_status_t st;
    uint32_t cnt = sizeof st / 4;
    memset(&st, 0, sizeof st);
    if (ipc_port_get_attributes(TASK, port, MACH_PORT_RECEIVE_STATUS, &st, &cnt)) return UINT32_MAX;
    return st.mps_msgcount;
}

/* What 23G90 libdispatch does with an EVFILT_MACHPORT event whose fflags
 * is MACH_RCV_TOO_LARGE: malloc(ext[1] + 68) and mach_msg2 on ke->data with
 * DISPATCH_DRAIN_OPTS, timeout 0. Returns the mach_msg result, *tag. */
static int dispatch_drain(const struct kevent_qos_s *ev, uint32_t *tag, uint32_t *size) {
    if (ev->fflags != MACH_RCV_TOO_LARGE || !ev->ext[1] || !ev->data) return -1;
    uint32_t cap = (uint32_t)ev->ext[1] + DISPATCH_TRAILER;
    uint8_t *buf = calloc(1, cap);
    int kr = ipc_msg(buf, DISPATCH_DRAIN_OPTS, 0, cap, (mach_port_name_t)ev->data, 0, 0, NULL, 0);
    if (kr == MACH_MSG_SUCCESS) {
        if (tag) memcpy(tag, buf + 24, 4);
        if (size) *size = ((mach_msg_header_t *)buf)->msgh_size;
    }
    free(buf);
    return kr;
}

/* ------------------------------------------------------------------ */
/* R1: libnotify common port (notify_register_dispatch).               */
/* ------------------------------------------------------------------ */
static void test_r1_notifyd_knote(void) {
    mach_port_name_t send = 0;
    ipc_lock();
    mach_port_name_t recv = ipc_notifyd_gen_port_locked(16, &send);
    ipc_unlock();
    assert(recv && send);
    /* DISPATCH_SOURCE_TYPE_MACH_RECV: readiness-only EV_DISPATCH knote. */
    check(knote_add(recv, 0, 0xa1) == 0, "r1: arm MACH_RECV source on notify port");
    evq_reset();
    ipc_lock();
    int ok = ipc_notifyd_deliver_locked(send, 77);
    ipc_unlock();
    check(ok == 1, "r1: notifyd delivered a post");
    check(queued(recv) == 1, "r1: post queued on the client port");
    check(evq_count_ident(recv) == 1,
          "r1: notify post fires the EVFILT_MACHPORT knote (notify_register_dispatch handler runs)");
    knote_del(recv, 0xa1);
}

/* ------------------------------------------------------------------ */
/* R2: stale deferred hook size destroys the real head message.        */
/* ------------------------------------------------------------------ */
static void test_r2_stale_hook_size(void) {
    mach_port_name_t p = new_port();
    check(knote_add(p, MACH_RCV_MSG, 0xb2) == 0, "r2: arm channel knote");
    evq_reset();
    g_hook_defer = 1;
    g_hq_n = 0;
    /* Thread X: small message; its hook is drained late. */
    check(send_sized(p, 100, 1, 0, 0) == 0, "r2: send small");
    /* The worker (woken by something else) re-arms and sees the small head. */
    knote_enable(p, 0xb2);
    struct kevent_qos_s ev;
    check(evq_pop(&ev) && ev.ext[1] == 100, "r2: re-arm reports the small head");
    uint32_t tag = 0;
    check(dispatch_drain(&ev, &tag, NULL) == 0 && tag == 1, "r2: small message received");
    knote_enable(p, 0xb2); /* queue empty: stays armed, no event */
    /* Thread Z: big message; hook also pending. */
    check(send_sized(p, 2000, 2, 0, 0) == 0, "r2: send big");
    /* X's stale hook (size 100) runs now, then Z's. */
    int fired_stale = g_hq_n >= 2;
    hq_fire(0);
    while (g_hq_n) hq_fire(0);
    g_hook_defer = 0;
    check(fired_stale, "r2: both hooks were deferred");
    int got = 0, lost = 0;
    while (evq_pop(&ev)) {
        int kr = dispatch_drain(&ev, &tag, NULL);
        if (kr == 0 && tag == 2) got = 1;
        if (kr == MACH_RCV_TOO_LARGE && !queued(p)) lost = 1;
        knote_enable(p, 0xb2);
    }
    check(!lost, "r2: a stale-size drain never destroys the queued message");
    check(got, "r2: big message delivered to the channel");
    knote_del(p, 0xb2);
    ipc_port_destroy(TASK, p);
}

/* ------------------------------------------------------------------ */
/* R3: kobject MIG reply to a MOVE_SEND_ONCE reply right.              */
/* ------------------------------------------------------------------ */
static void test_r3_kobject_reply_send_once_name(void) {
    mach_port_name_t r = new_port();
    check(knote_add(r, 0, 0xc3) == 0, "r3: arm MACH_RECV source on reply port");
    mach_port_t once = 0;
    int acquired = 0;
    check(ipc_port_extract_right(TASK, r, MACH_MSG_TYPE_MAKE_SEND_ONCE, &once, &acquired) == 0 && once != r,
          "r3: send-once right has its own name");
    evq_reset();
    mach_msg_header_t h;
    memset(&h, 0, sizeof h);
    h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MOVE_SEND_ONCE);
    h.msgh_size = sizeof h;
    h.msgh_remote_port = 0x104; /* host port: unknown kobject routine -> MIG_BAD_ID reply */
    h.msgh_local_port = once;
    h.msgh_id = 4321;
    check(ipc_msg(&h, MACH_SEND_MSG, sizeof h, 0, 0, 0, 0, NULL, 0) == 0, "r3: send to kobject");
    check(queued(r) == 1, "r3: MIG_BAD_ID reply queued on the receive port");
    check(evq_count_ident(r) == 1, "r3: reply fires the knote on the receive port");
    int type = 0;
    check(ipc_port_type(TASK, once, &type) == KERN_INVALID_NAME,
          "r3: the moved send-once name is consumed by the send");
    knote_del(r, 0xc3);
    ipc_port_destroy(TASK, r);
}

/* ------------------------------------------------------------------ */
/* R4/R5: immediate notifications.                                     */
/* ------------------------------------------------------------------ */
static int rcv_notification(mach_port_name_t n, uint32_t *id, uint32_t *value) {
    uint8_t buf[256];
    memset(buf, 0, sizeof buf);
    int kr = ipc_msg(buf, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof buf, n, 0, 0, NULL, 0);
    if (kr == 0) {
        mach_dead_name_notification_t *m = (void *)buf;
        *id = (uint32_t)m->not_header.msgh_id;
        *value = m->not_header.msgh_size >= sizeof *m ? m->not_port : 0;
    }
    return kr;
}

static void test_r4_dead_name_immediate(void) {
    mach_port_name_t d = 0, n = new_port();
    assert(ipc_port_allocate(TASK, MACH_PORT_RIGHT_DEAD_NAME, &d) == 0);
    mach_port_t prev = 1;
    int kr = ipc_port_request_notification(TASK, d, MACH_NOTIFY_DEAD_NAME, 1, n,
                                           MACH_MSG_TYPE_MAKE_SEND_ONCE, &prev);
    check(kr == KERN_SUCCESS, "r4: DEAD_NAME request with sync=1 on a dead name succeeds");
    uint32_t id = 0, val = 0;
    check(rcv_notification(n, &id, &val) == 0 && id == MACH_NOTIFY_DEAD_NAME && val == d,
          "r4: immediate MACH_NOTIFY_DEAD_NAME delivered");
    uint32_t refs = 0;
    ipc_port_get_refs(TASK, d, MACH_PORT_RIGHT_DEAD_NAME, &refs);
    check(refs == 2, "r4: the notification adds a dead-name uref");
    kr = ipc_port_request_notification(TASK, d, MACH_NOTIFY_DEAD_NAME, 0, n,
                                       MACH_MSG_TYPE_MAKE_SEND_ONCE, &prev);
    check(kr == KERN_INVALID_ARGUMENT, "r4: without sync a dead name is KERN_INVALID_ARGUMENT");
    ipc_port_destroy(TASK, n);
}

static void test_r5_send_possible_immediate(void) {
    mach_port_name_t p = new_port(), n = new_port();
    assert(ipc_port_insert_right(TASK, p, p, MACH_MSG_TYPE_MAKE_SEND) == 0);
    mach_port_t prev = 1;
    int kr = ipc_port_request_notification(TASK, p, NOTIFY_SEND_POSSIBLE, NOTIFY_SEND_POSSIBLE, n,
                                           MACH_MSG_TYPE_MAKE_SEND_ONCE, &prev);
    check(kr == KERN_SUCCESS, "r5: SEND_POSSIBLE request accepted");
    uint32_t id = 0, val = 0;
    check(rcv_notification(n, &id, &val) == 0 && id == NOTIFY_SEND_POSSIBLE && val == p,
          "r5: immediate MACH_NOTIFY_SEND_POSSIBLE on a non-full port (dispatch MACH_SEND source fires)");
    ipc_port_destroy(TASK, p);
    ipc_port_destroy(TASK, n);
}

/* ------------------------------------------------------------------ */
/* R6: qlimit-1 wakeup port coalescing.                                */
/* ------------------------------------------------------------------ */
static void test_r6_wakeup_coalescing(void) {
    mach_port_options_t o;
    memset(&o, 0, sizeof o);
    o.flags = MPO_QLIMIT | MPO_INSERT_SEND_RIGHT;
    o.mpl.mpl_qlimit = 1;
    mach_port_name_t wake = 0;
    assert(ipc_port_construct(TASK, &o, 0, &wake) == 0);
    int timed_out = 0;
    for (int i = 0; i < 200; i++) {
        mach_msg_header_t h;
        memset(&h, 0, sizeof h);
        h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
        h.msgh_size = sizeof h;
        h.msgh_remote_port = wake;
        int kr = ipc_msg(&h, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof h, 0, 0, 0, 0, NULL, 0);
        timed_out += kr == MACH_SEND_TIMED_OUT;
    }
    char msg[160];
    snprintf(msg, sizeof msg, "r6: 200 CFRunLoopWakeUp sends to a qlimit-1 port queue 1 message (queued %u)",
             queued(wake));
    check(queued(wake) == 1, msg);
    check(timed_out == 199, "r6: the other 199 return MACH_SEND_TIMED_OUT");
    ipc_port_destroy(TASK, wake);
}

/* ------------------------------------------------------------------ */
/* R7/R8: LP64 descriptor layouts (mach/message.h).                    */
/* ------------------------------------------------------------------ */
struct __attribute__((packed, aligned(4))) lp64_ool_ports_desc { /* 16 bytes */
    uint64_t address;
    uint8_t deallocate, copy, disposition, type;
    uint32_t count;
};
struct __attribute__((packed, aligned(4))) lp64_guarded_desc { /* 16 bytes */
    uint64_t context;
    uint16_t flags;
    uint8_t disposition, type;
    uint32_t name;
};
_Static_assert(sizeof(struct lp64_ool_ports_desc) == 16, "LP64 mach_msg_ool_ports_descriptor_t");
_Static_assert(sizeof(struct lp64_guarded_desc) == 16, "LP64 mach_msg_guarded_port_descriptor_t");

static void test_r7_ool_ports_then_port(void) {
    mach_port_name_t dest = new_port(), carried = new_port();
    struct __attribute__((packed, aligned(4))) {
        mach_msg_header_t h;
        mach_msg_body_t body;
        struct lp64_ool_ports_desc ool;
        mach_msg_port_descriptor_t port;
    } m;
    memset(&m, 0, sizeof m);
    mach_port_name_t names[1] = {carried};
    m.h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MAKE_SEND, 0) | MACH_MSGH_BITS_COMPLEX;
    m.h.msgh_size = sizeof m;
    m.h.msgh_remote_port = dest;
    m.body.msgh_descriptor_count = 2;
    m.ool.address = (uint64_t)(uintptr_t)names;
    m.ool.disposition = MACH_MSG_TYPE_MAKE_SEND;
    m.ool.type = MACH_MSG_OOL_PORTS_DESCRIPTOR;
    m.ool.count = 1;
    m.port.name = carried;
    m.port.disposition = MACH_MSG_TYPE_MAKE_SEND;
    m.port.type = MACH_MSG_PORT_DESCRIPTOR;
    int kr = ipc_msg(&m, MACH_SEND_MSG, sizeof m, 0, 0, 0, 0, NULL, 0);
    char msg[160];
    snprintf(msg, sizeof msg, "r7: [OOL_PORTS(16 B), PORT] message is accepted (kr=0x%x)", kr);
    gap(kr == 0, msg);
    if (!kr) {
        uint8_t buf[512];
        memset(buf, 0, sizeof buf);
        kr = ipc_msg(buf, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof buf, dest, 0, 0, NULL, 0);
        mach_msg_port_descriptor_t *pd = (void *)(buf + 28 + 16);
        gap(kr == 0 && pd->type == MACH_MSG_PORT_DESCRIPTOR && pd->name == carried,
              "r7: the port descriptor after OOL_PORTS carries the right");
    }
    ipc_port_destroy(TASK, dest);
    ipc_port_destroy(TASK, carried);
}

static void test_r8_guarded_port_descriptor(void) {
    mach_port_name_t dest = new_port(), moved = new_port();
    struct __attribute__((packed, aligned(4))) {
        mach_msg_header_t h;
        mach_msg_body_t body;
        struct lp64_guarded_desc g;
    } m;
    memset(&m, 0, sizeof m);
    m.h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MAKE_SEND, 0) | MACH_MSGH_BITS_COMPLEX;
    m.h.msgh_size = sizeof m;
    m.h.msgh_remote_port = dest;
    m.body.msgh_descriptor_count = 1;
    m.g.context = 0x1122334455667788ull;
    m.g.flags = 0x2 /* MACH_MSG_GUARD_FLAGS_UNGUARDED_ON_SEND */;
    m.g.disposition = MACH_MSG_TYPE_MOVE_RECEIVE;
    m.g.type = MACH_MSG_GUARDED_PORT_DESCRIPTOR;
    m.g.name = moved;
    int kr = ipc_msg(&m, MACH_SEND_MSG, sizeof m, 0, 0, 0, 0, NULL, 0);
    char msg[160];
    snprintf(msg, sizeof msg, "r8: guarded MOVE_RECEIVE descriptor (name at +12) is accepted (kr=0x%x)", kr);
    gap(kr == 0, msg);
    int type = 0;
    gap(kr || (ipc_port_type(TASK, moved, &type) != 0 || !(type & MACH_PORT_TYPE_RECEIVE)),
          "r8: the receive right left the sender's name");
    ipc_port_destroy(TASK, dest);
    ipc_port_destroy(TASK, moved);
}

/* ------------------------------------------------------------------ */
/* R9: run-loop thread teardown ("error 17 while trying to free port   */
/* set", CoreFoundation __CFRunLoopModeDeallocate).                     */
/* ------------------------------------------------------------------ */
struct cf_mode { mach_port_name_t set, queue, timer; };
static void cf_mode_init(struct cf_mode *m, mach_port_name_t wake) {
    assert(ipc_port_allocate(TASK, MACH_PORT_RIGHT_PORT_SET, &m->set) == 0);
    mach_port_options_t o;
    memset(&o, 0, sizeof o);
    o.flags = MPO_CONTEXT_AS_GUARD | MPO_STRICT | MPO_INSERT_SEND_RIGHT | MPO_QLIMIT;
    o.mpl.mpl_qlimit = 1;
    assert(ipc_port_construct(TASK, &o, 0xd15a7c4, &m->queue) == 0); /* dispatch runloop queue */
    m->timer = ipc_mk_timer_create();
    assert(ipc_port_insert_member(TASK, m->queue, m->set) == 0);
    assert(ipc_port_insert_member(TASK, m->timer, m->set) == 0);
    assert(ipc_port_insert_member(TASK, wake, m->set) == 0);
}
static int cf_mode_dealloc(struct cf_mode *m) {
    int kr = ipc_port_mod_refs(TASK, m->set, MACH_PORT_RIGHT_PORT_SET, -1); /* 23G90 order */
    ipc_port_destruct(TASK, m->queue, -1, 0xd15a7c4);
    ipc_mk_timer_destroy(m->timer);
    return kr;
}
static void test_r9_runloop_teardown(void) {
    int bad = 0;
    for (int round = 0; round < 50; round++) {
        mach_port_options_t o;
        memset(&o, 0, sizeof o);
        o.flags = MPO_QLIMIT | MPO_INSERT_SEND_RIGHT;
        o.mpl.mpl_qlimit = 1;
        mach_port_name_t wake = 0;
        assert(ipc_port_construct(TASK, &o, 0, &wake) == 0);
        struct cf_mode modes[3];
        for (int i = 0; i < 3; i++) cf_mode_init(&modes[i], wake);
        /* NSMachPort source1 (CFMachPortCreate + addPort:forMode:). */
        mach_port_name_t nsport = new_port();
        assert(ipc_port_insert_right(TASK, nsport, nsport, MACH_MSG_TYPE_MAKE_SEND) == 0);
        for (int i = 0; i < 3; i++) ipc_port_insert_member(TASK, nsport, modes[i].set);
        ipc_mk_timer_arm(modes[0].timer, 0);
        /* Some traffic, then the NSThread exits: the NSMachPort is invalidated
         * (receive dropped, then the send right) and the run loop freed. */
        send_sized(nsport, 64, 1, 0, 0);
        ipc_port_mod_refs(TASK, nsport, MACH_PORT_RIGHT_RECEIVE, -1);
        ipc_port_deallocate(TASK, nsport);
        for (int i = 0; i < 3; i++) {
            int kr = cf_mode_dealloc(&modes[i]);
            if (kr && !bad++) printf("r9: round %d mode %d: error %d while trying to free port set 0x%x\n",
                                     round, i, kr, modes[i].set);
        }
        ipc_port_destruct(TASK, wake, -1, 0);
    }
    check(!bad, "r9: run-loop teardown frees every mode port set (no 'error 17 while trying to free port set')");

    /* R10: a right inserted under a port-set name must be refused; it used
     * to retype the set into a dead name once the inserted port died. */
    mach_port_name_t set = 0, other = new_port();
    assert(ipc_port_allocate(TASK, MACH_PORT_RIGHT_PORT_SET, &set) == 0);
    int kr = ipc_port_insert_right(TASK, set, other, MACH_MSG_TYPE_MAKE_SEND);
    check(kr == KERN_NAME_EXISTS, "r10: insert_right under a port-set name is KERN_NAME_EXISTS");
    ipc_port_mod_refs(TASK, other, MACH_PORT_RIGHT_RECEIVE, -1);
    kr = ipc_port_mod_refs(TASK, set, MACH_PORT_RIGHT_PORT_SET, -1);
    char msg[120];
    snprintf(msg, sizeof msg, "r10: the port set is still freeable after that port died (kr=%d)", kr);
    check(kr == KERN_SUCCESS, msg);
    /* A failed insert under a fresh name leaves no entry behind. */
    mach_port_name_t recv = new_port(), fresh = (0x7f0u << 8) | 3;
    kr = ipc_port_insert_right(TASK, fresh, recv, MACH_MSG_TYPE_COPY_SEND); /* recv has no send right */
    int type = 0;
    check(kr == KERN_INVALID_RIGHT && ipc_port_type(TASK, fresh, &type) == KERN_INVALID_NAME,
          "r10: a rejected insert creates no typeless name");
    ipc_port_destroy(TASK, recv);
}

/* ------------------------------------------------------------------ */
/* M: randomized interleaving model check.                             */
/* ------------------------------------------------------------------ */
#define M_PORTS 3
#define M_MAX_MSGS 256
static uint64_t g_rng;
static uint32_t rnd(uint32_t n) {
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 7;
    g_rng ^= g_rng << 17;
    return (uint32_t)(g_rng % n);
}

struct model_port {
    mach_port_name_t name;
    uint32_t sent[M_MAX_MSGS];
    int nsent, nrecv;
};

/* Returns the number of invariant violations for one seed. */
static int model_run(uint64_t seed, int steps, char *why, size_t whylen) {
    static const uint32_t sizes[] = {28, 64, 200, 520, 1000, 1500, 3000};
    struct model_port mp[M_PORTS];
    int bad = 0;
    g_rng = seed * 2654435761u + 1;
    evq_reset();
    g_hq_n = 0;
    g_hook_defer = 1;
    for (int i = 0; i < M_PORTS; i++) {
        memset(&mp[i], 0, sizeof mp[i]);
        mp[i].name = new_port();
        assert(knote_add(mp[i].name, MACH_RCV_MSG, 0x900 + i) == 0);
    }
    uint32_t tagseq = 1;
    for (int s = 0; s < steps; s++) {
        uint32_t op = rnd(10);
        if (op < 4) { /* send */
            int i = rnd(M_PORTS);
            if (mp[i].nsent < M_MAX_MSGS) {
                uint32_t tag = tagseq++;
                if (send_sized(mp[i].name, sizes[rnd(7)], tag, 0, 0) == 0) mp[i].sent[mp[i].nsent++] = tag;
            }
        } else if (op < 7) { /* a late hook fires */
            if (g_hq_n) hq_fire(rnd((uint32_t)g_hq_n));
        } else { /* the worker drains one delivered event and re-arms */
            struct kevent_qos_s ev;
            if (!evq_pop(&ev)) continue;
            int i = (int)(ev.udata - 0x900);
            uint32_t tag = 0;
            int kr = dispatch_drain(&ev, &tag, NULL);
            if (kr == 0) {
                if (mp[i].nrecv >= mp[i].nsent || mp[i].sent[mp[i].nrecv] != tag) {
                    if (!bad++) snprintf(why, whylen, "seed %llu: out-of-order/unknown tag %u on port %d",
                                         (unsigned long long)seed, tag, i);
                } else mp[i].nrecv++;
            } else if (kr == MACH_RCV_TOO_LARGE && queued(mp[i].name) < (uint32_t)(mp[i].nsent - mp[i].nrecv)) {
                /* The head was destroyed instead of staying queued. */
                if (!bad++) snprintf(why, whylen, "seed %llu: drain destroyed a message (TOO_LARGE, ext1=%llu)",
                                     (unsigned long long)seed, (unsigned long long)ev.ext[1]);
                mp[i].nrecv++; /* account the destroyed head as gone */
            }
            knote_enable(mp[i].name, 0x900 + i);
        }
    }
    /* Quiesce: every hook runs, the worker drains until nothing is left. */
    while (g_hq_n) hq_fire(0);
    g_hook_defer = 0;
    for (int guard = 0; guard < 100000; guard++) {
        struct kevent_qos_s ev;
        if (!evq_pop(&ev)) break;
        int i = (int)(ev.udata - 0x900);
        uint32_t tag = 0;
        int kr = dispatch_drain(&ev, &tag, NULL);
        if (kr == 0 && mp[i].nrecv < mp[i].nsent && mp[i].sent[mp[i].nrecv] == tag) mp[i].nrecv++;
        else if (kr == MACH_RCV_TOO_LARGE && queued(mp[i].name) < (uint32_t)(mp[i].nsent - mp[i].nrecv)) {
            if (!bad++) snprintf(why, whylen, "seed %llu: drain destroyed a message at quiesce",
                                 (unsigned long long)seed);
            mp[i].nrecv++;
        }
        knote_enable(mp[i].name, 0x900 + i);
    }
    for (int i = 0; i < M_PORTS; i++) {
        if (mp[i].nrecv != mp[i].nsent || queued(mp[i].name)) {
            if (!bad++) snprintf(why, whylen, "seed %llu: port %d sent %d received %d still queued %u (stranded)",
                                 (unsigned long long)seed, i, mp[i].nsent, mp[i].nrecv, queued(mp[i].name));
        }
        knote_del(mp[i].name, 0x900 + i);
        ipc_port_destroy(TASK, mp[i].name);
    }
    return bad;
}

static void test_model(void) {
    int failing = 0;
    char why[200] = "", first[200] = "";
    const int seeds = 400;
    for (uint64_t seed = 1; seed <= (uint64_t)seeds; seed++) {
        if (model_run(seed, 300, why, sizeof why)) {
            if (!failing++) memcpy(first, why, sizeof first);
        }
    }
    char msg[320];
    snprintf(msg, sizeof msg, "model: %d/%d random interleavings lose or strand a message (first: %s)",
             failing, seeds, first);
    check(failing == 0, msg);
}

/* ------------------------------------------------------------------ */
/* P: thundering herd (informational, never fails).                    */
/* ------------------------------------------------------------------ */
struct idle_rcv { mach_port_name_t set; pthread_t thr; };
static void *idle_main(void *arg) {
    struct idle_rcv *r = arg;
    uint8_t buf[512];
    ipc_msg(buf, 0x07000806u, 0, sizeof buf, r->set, 0, 0, NULL, 0); /* CF receive, no timeout */
    return NULL;
}
static mach_port_name_t g_pp_a, g_pp_b;
static volatile int g_pp_rounds;
static void *pong_main(void *arg) {
    (void)arg;
    uint8_t buf[256];
    for (int i = 0; i < g_pp_rounds; i++) {
        ipc_msg(buf, MACH_RCV_MSG, 0, sizeof buf, g_pp_a, 0, 0, NULL, 0);
        send_sized(g_pp_b, 32, (uint32_t)i, 0, 0);
    }
    return NULL;
}
static double pingpong_us(int rounds) {
    g_pp_rounds = rounds;
    pthread_t t;
    pthread_create(&t, NULL, pong_main, NULL);
    uint8_t buf[256];
    uint64_t t0 = clock_ns();
    for (int i = 0; i < rounds; i++) {
        send_sized(g_pp_a, 32, (uint32_t)i, 0, 0);
        ipc_msg(buf, MACH_RCV_MSG, 0, sizeof buf, g_pp_b, 0, 0, NULL, 0);
    }
    uint64_t dt = clock_ns() - t0;
    pthread_join(t, NULL);
    return (double)dt / 1000.0 / rounds;
}
static void perf_herd(void) {
    /* A realistic namespace: ~1200 live names (apps reach 800-1500). */
    static mach_port_name_t filler[1200];
    for (int i = 0; i < 1200; i++) filler[i] = new_port();
    g_pp_a = new_port();
    g_pp_b = new_port();
    double base = pingpong_us(3000);
    struct idle_rcv idle[10];
    for (int i = 0; i < 10; i++) {
        assert(ipc_port_allocate(TASK, MACH_PORT_RIGHT_PORT_SET, &idle[i].set) == 0);
        mach_port_name_t m = new_port();
        ipc_port_insert_member(TASK, m, idle[i].set);
        pthread_create(&idle[i].thr, NULL, idle_main, &idle[i]);
    }
    usleep(50000);
    double herd = pingpong_us(3000);
    for (int i = 0; i < 10; i++) ipc_port_mod_refs(TASK, idle[i].set, MACH_PORT_RIGHT_PORT_SET, -1);
    for (int i = 0; i < 10; i++) pthread_join(idle[i].thr, NULL);
    printf("PERF ping-pong round trip: %.1f us with no idle receivers, %.1f us with 10 idle run-loop "
           "receivers on unrelated port sets (%.1fx)\n", base, herd, herd / base);
    for (int i = 0; i < 1200; i++) ipc_port_destroy(TASK, filler[i]);
}

int main(int argc, char **argv) {
    for (int i = 1; i < argc; i++) g_strict |= !strcmp(argv[i], "--strict");
    harness_init();
    test_r1_notifyd_knote();
    test_r2_stale_hook_size();
    test_r3_kobject_reply_send_once_name();
    test_r4_dead_name_immediate();
    test_r5_send_possible_immediate();
    test_r6_wakeup_coalescing();
    test_r7_ool_ports_then_port();
    test_r8_guarded_port_descriptor();
    test_r9_runloop_teardown();
    test_model();
    for (int i = 1; i < argc; i++) if (!strcmp(argv[i], "--perf")) perf_herd();
    printf("ipc_review_test: %d/%d checks passed, %d known gaps\n", g_checks - g_failures, g_checks, g_gaps);
    return g_failures ? 1 : 0;
}
