/* runloop_wake_secondary_test: CFRunLoopWakeUp on a secondary thread (w32).
 *
 * Discord 357.0 (React Native bridgeless) stalls on its splash: the work
 * that -[RCTInstance _start] posts to the JS thread with
 * CFRunLoopPerformBlock + CFRunLoopWakeUp never runs. CoreFoundation 23G90
 * wakes a run loop like this (disassembled from the DSC):
 *
 *   __CFRunLoopCreate      mach_port_construct -> rl->_wakeUpPort
 *   __CFRunLoopCopyMode    for EVERY mode: mach_port_allocate(PORT_SET),
 *                          then mach_port_insert_member of the mode queue
 *                          port, the mode mk_timer port and rl->_wakeUpPort
 *   CFRunLoopWakeUp        mach_msg(SEND|SEND_TIMEOUT, 0x18 bytes, id 0,
 *                          remote = rl->_wakeUpPort, timeout 0)
 *   __CFRunLoopServiceMachPort  mach_msg(RCV|LARGE|VOUCHER|trailer
 *                          0x07000806 [+RCV_TIMEOUT]) on the mode's set;
 *                          livePort = msgh_local_port
 *
 * XNU lets one receive right belong to several port sets. ipc.c kept one
 * pset_name per port, so creating a second mode moved the wakeup port out
 * of the first mode's set: a loop sleeping in the older mode then never
 * woke on CFRunLoopWakeUp. ipc.c also did not wake a receiver already
 * blocked on a set when a port with queued messages was inserted into it.
 *
 * Drives the REAL ipc.c + kevent.c (host build, -DKEVENT_HOST_TEST=1, see
 * tools/host_tests.sh). Thread B blocks in mach_msg receive on a set while
 * thread A sends a CFRunLoopWakeUp-shaped message; B must wake within
 * 50 ms in every ordering. The multi-mode, insert-after-block and
 * multi-set knote checks FAIL on the unpatched tree.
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
/* Stubs for symbols the real kevent.c / ipc.c need.                  */
/* ------------------------------------------------------------------ */

static uint64_t clock_ns(void) {
    struct timespec ts;
    assert(clock_gettime(CLOCK_MONOTONIC, &ts) == 0);
    return (uint64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}
/* 24 MHz-style ticks with an unrelated epoch, like kevent_pset_test. */
uint64_t _mach_absolute_time(void) {
    return UINT64_C(2000000000000000000) + clock_ns() / 125 * 3;
}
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

/* Workqueue stubs: record EVFILT_MACHPORT deliveries (set knotes). */
static pthread_mutex_t g_ev_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_ev_idents[64];
static int g_ev_count;
int workq_dispatch_kevent(uint64_t wlh, const struct kevent_qos_s *ev, int nevents, int qos) {
    (void)wlh; (void)qos;
    pthread_mutex_lock(&g_ev_lock);
    for (int i = 0; i < nevents && g_ev_count < 64; i++) g_ev_idents[g_ev_count++] = ev[i].ident;
    pthread_mutex_unlock(&g_ev_lock);
    return 1;
}
void workq_lock(void) {}
void workq_unlock(void) {}
int workq_is_wlh_busy(uint64_t wlh) { (void)wlh; return 0; }
int workq_set_wlh_busy(uint64_t wlh, int busy) { (void)wlh; (void)busy; return 1; }

/* ------------------------------------------------------------------ */
/* Harness.                                                           */
/* ------------------------------------------------------------------ */

#define TASK 0x103
#define WAKE_LIMIT_NS (50ull * 1000 * 1000)
#define CF_RCV_OPTS 0x07000806u /* __CFRunLoopServiceMachPort, no timeout */

static int g_checks, g_failures;
static void check(int cond, const char *what) {
    g_checks++;
    if (!cond) {
        g_failures++;
        printf("FAIL: %s\n", what);
    }
}

static void sleep_ms(unsigned ms) {
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

/* A CFRunLoop: one wakeup port (qlimit 1 + send right, like
 * __CFRunLoopCreate) and per-mode sets built like __CFRunLoopCopyMode. */
struct cf_mode {
    mach_port_name_t set, queue_port, timer_port;
};
struct cf_loop {
    mach_port_name_t wake;
    struct cf_mode modes[4];
    int nmodes;
};

static void cf_loop_init(struct cf_loop *rl) {
    memset(rl, 0, sizeof *rl);
    mach_port_options_t o;
    memset(&o, 0, sizeof o);
    o.flags = MPO_QLIMIT | MPO_INSERT_SEND_RIGHT;
    o.mpl.mpl_qlimit = 1;
    assert(ipc_port_construct(TASK, &o, 0, &rl->wake) == 0);
}

static int cf_loop_add_mode(struct cf_loop *rl) {
    struct cf_mode *m = &rl->modes[rl->nmodes];
    assert(ipc_port_allocate(TASK, MACH_PORT_RIGHT_PORT_SET, &m->set) == 0);
    assert(ipc_port_allocate(TASK, MACH_PORT_RIGHT_RECEIVE, &m->queue_port) == 0);
    m->timer_port = ipc_mk_timer_create();
    assert(m->timer_port);
    int kr = 0;
    kr |= ipc_port_insert_member(TASK, m->queue_port, m->set);
    kr |= ipc_port_insert_member(TASK, m->timer_port, m->set);
    kr |= ipc_port_insert_member(TASK, rl->wake, m->set); /* CF crashes if this fails */
    check(kr == 0, "every mode's set accepts the shared wakeup port");
    return rl->nmodes++;
}

/* CFRunLoopWakeUp. */
static int cf_wakeup(mach_port_name_t wake) {
    mach_msg_header_t h;
    memset(&h, 0, sizeof h);
    h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
    h.msgh_size = sizeof h;
    h.msgh_remote_port = wake;
    int kr = ipc_msg(&h, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof h, 0, 0, 0, 0, NULL, 0);
    return kr == MACH_MSG_SUCCESS || kr == MACH_SEND_TIMED_OUT ? 0 : kr;
}

static int send_plain(mach_port_name_t dest) {
    mach_msg_header_t h;
    memset(&h, 0, sizeof h);
    h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
    h.msgh_size = sizeof h;
    h.msgh_remote_port = dest;
    h.msgh_id = 4242;
    return ipc_msg(&h, MACH_SEND_MSG, sizeof h, 0, 0, 0, 0, NULL, 0);
}

/* Thread B: one __CFRunLoopServiceMachPort receive on a set. */
struct waiter {
    mach_port_name_t set;
    uint32_t timeout_ms; /* 0: TIMEOUT_INFINITY */
    pthread_t thr;
    volatile int entered;
    int kr;
    mach_port_name_t live;
    uint64_t done_ns;
};

static void *waiter_main(void *arg) {
    struct waiter *w = arg;
    uint8_t buf[3 * 1024];
    mach_msg_header_t *h = (mach_msg_header_t *)buf;
    memset(buf, 0, 64);
    h->msgh_local_port = w->set;
    h->msgh_size = sizeof buf;
    uint64_t opt = CF_RCV_OPTS | (w->timeout_ms ? MACH_RCV_TIMEOUT : 0);
    __atomic_store_n(&w->entered, 1, __ATOMIC_RELEASE);
    w->kr = ipc_msg(buf, opt, 0, sizeof buf, w->set, w->timeout_ms, 0, NULL, 0);
    w->live = h->msgh_local_port;
    w->done_ns = clock_ns();
    return NULL;
}

static void waiter_start(struct waiter *w, mach_port_name_t set, uint32_t timeout_ms) {
    memset(w, 0, sizeof *w);
    w->set = set;
    w->timeout_ms = timeout_ms;
    assert(pthread_create(&w->thr, NULL, waiter_main, w) == 0);
    while (!__atomic_load_n(&w->entered, __ATOMIC_ACQUIRE)) sched_yield();
    sleep_ms(15); /* let B reach the futex sleep */
}

/* Waits up to 2 s (so an unpatched tree reports instead of hanging), then
 * cancels a stuck receiver by destroying its set. Returns wake latency. */
static uint64_t waiter_finish(struct waiter *w, uint64_t sent_ns, const char *what) {
    uint64_t deadline = clock_ns() + 2000000000ull;
    while (!w->done_ns && clock_ns() < deadline) sleep_ms(1);
    if (!w->done_ns) {
        char msg[160];
        snprintf(msg, sizeof msg, "%s: receiver still asleep after 2 s", what);
        check(0, msg);
        ipc_port_mod_refs(TASK, w->set, MACH_PORT_RIGHT_PORT_SET, -1);
        pthread_join(w->thr, NULL);
        return UINT64_MAX;
    }
    pthread_join(w->thr, NULL);
    uint64_t lat = w->done_ns > sent_ns ? w->done_ns - sent_ns : 0;
    char msg[160];
    snprintf(msg, sizeof msg, "%s: woke in %llu us (< 50 ms)", what, (unsigned long long)(lat / 1000));
    check(lat < WAKE_LIMIT_NS, msg);
    return lat;
}

/* ------------------------------------------------------------------ */
/* Scenarios.                                                         */
/* ------------------------------------------------------------------ */

/* 1. JS thread shape: one mode, B already asleep, A wakes it. */
static void test_single_mode_wake_after_block(void) {
    struct cf_loop rl;
    cf_loop_init(&rl);
    int d = cf_loop_add_mode(&rl);
    struct waiter w;
    waiter_start(&w, rl.modes[d].set, 0);
    uint64_t t = clock_ns();
    check(cf_wakeup(rl.wake) == 0, "t1: CFRunLoopWakeUp send");
    waiter_finish(&w, t, "t1 single mode, wake after block");
    check(w.kr == MACH_MSG_SUCCESS, "t1: receive succeeded");
    check(w.live == rl.wake, "t1: livePort is the wakeup port");
}

/* 2. Wake sent before B blocks: the message stays queued and B returns at once. */
static void test_wake_before_block(void) {
    struct cf_loop rl;
    cf_loop_init(&rl);
    int d = cf_loop_add_mode(&rl);
    uint64_t t = clock_ns();
    check(cf_wakeup(rl.wake) == 0, "t2: early wakeup send");
    struct waiter w;
    waiter_start(&w, rl.modes[d].set, 0);
    waiter_finish(&w, t + 15000000ull, "t2 wake queued before block");
    check(w.live == rl.wake, "t2: livePort is the wakeup port");
}

/* 3. Main-thread / multi-mode shape: the loop sleeps in the FIRST mode
 * after more modes were created. Fails with single-set membership. */
static void test_multi_mode_wake(void) {
    struct cf_loop rl;
    cf_loop_init(&rl);
    int d = cf_loop_add_mode(&rl); /* kCFRunLoopDefaultMode */
    cf_loop_add_mode(&rl);         /* UITrackingRunLoopMode */
    cf_loop_add_mode(&rl);         /* GSEventReceiveRunLoopMode */
    check(ipc_port_insert_member(TASK, rl.wake, rl.modes[d].set) == KERN_ALREADY_IN_SET,
          "t3: re-insert into the first set reports KERN_ALREADY_IN_SET");
    mach_port_status_t st;
    uint32_t cnt = sizeof st / sizeof(uint32_t);
    check(ipc_port_get_attributes(TASK, rl.wake, MACH_PORT_RECEIVE_STATUS, &st, &cnt) == 0 && st.mps_pset == 3,
          "t3: mps_pset counts all three containing sets");
    for (int m = 0; m < rl.nmodes; m++) {
        struct waiter w;
        waiter_start(&w, rl.modes[m].set, 0);
        uint64_t t = clock_ns();
        check(cf_wakeup(rl.wake) == 0, "t3: wakeup send");
        char what[64];
        snprintf(what, sizeof what, "t3 multi-mode loop sleeping in mode %d", m);
        waiter_finish(&w, t, what);
        check(w.live == rl.wake, "t3: livePort is the wakeup port");
    }
}

/* 4. Port inserted into the set AFTER B blocked, message already queued. */
static void test_insert_after_block_with_queued(void) {
    mach_port_name_t set, port;
    assert(ipc_port_allocate(TASK, MACH_PORT_RIGHT_PORT_SET, &set) == 0);
    assert(ipc_port_allocate(TASK, MACH_PORT_RIGHT_RECEIVE, &port) == 0);
    assert(ipc_port_insert_right(TASK, port, port, MACH_MSG_TYPE_MAKE_SEND) == 0);
    struct waiter w;
    waiter_start(&w, set, 0);
    check(send_plain(port) == 0, "t4: send to non-member");
    sleep_ms(10);
    check(!w.done_ns, "t4: non-member message does not wake the set");
    uint64_t t = clock_ns();
    check(ipc_port_insert_member(TASK, port, set) == 0, "t4: insert member after block");
    waiter_finish(&w, t, "t4 insert member with queued message after block");
    check(w.live == port, "t4: received from the inserted member");
}

/* 5. Port inserted after B blocked, wakeup sent afterwards. */
static void test_insert_after_block_then_send(void) {
    struct cf_loop rl;
    cf_loop_init(&rl);
    mach_port_name_t set;
    assert(ipc_port_allocate(TASK, MACH_PORT_RIGHT_PORT_SET, &set) == 0);
    struct waiter w;
    waiter_start(&w, set, 0);
    check(ipc_port_insert_member(TASK, rl.wake, set) == 0, "t5: insert after block");
    sleep_ms(5);
    uint64_t t = clock_ns();
    check(cf_wakeup(rl.wake) == 0, "t5: wakeup send");
    waiter_finish(&w, t, "t5 insert then wake");
}

/* 6. MACH_RCV_TIMEOUT receive (finite CFRunLoopRunInMode) wakes early. */
static void test_timeout_receive_wakes_early(void) {
    struct cf_loop rl;
    cf_loop_init(&rl);
    int d = cf_loop_add_mode(&rl);
    cf_loop_add_mode(&rl);
    struct waiter w;
    waiter_start(&w, rl.modes[d].set, 1000);
    uint64_t t = clock_ns();
    check(cf_wakeup(rl.wake) == 0, "t6: wakeup send");
    waiter_finish(&w, t, "t6 RCV_TIMEOUT 1 s woken by wakeup");
    check(w.kr == MACH_MSG_SUCCESS, "t6: not a timeout");
}

/* 7. Armed mode mk_timer (far future) in the set: the wakeup still wins,
 * and a near timer still fires on its own. */
static void test_timer_port_in_set(void) {
    struct cf_loop rl;
    cf_loop_init(&rl);
    int d = cf_loop_add_mode(&rl);
    cf_loop_add_mode(&rl);
    struct cf_mode *m = &rl.modes[d];
    uint64_t now = _mach_absolute_time();
    ipc_mk_timer_arm(m->timer_port, now + 24ull * 1000000 * 60); /* ~60 s */
    struct waiter w;
    waiter_start(&w, m->set, 0);
    uint64_t t = clock_ns();
    check(cf_wakeup(rl.wake) == 0, "t7: wakeup send");
    waiter_finish(&w, t, "t7 wake with far timer armed");
    check(w.live == rl.wake, "t7: livePort is the wakeup port, not the timer");
    ipc_mk_timer_cancel(m->timer_port, NULL);

    now = _mach_absolute_time();
    ipc_mk_timer_arm(m->timer_port, now + 24ull * 1000 * 20); /* 20 ms */
    t = clock_ns();
    waiter_start(&w, m->set, 0);
    waiter_finish(&w, t + 20000000ull, "t7 near timer fires");
    check(w.live == m->timer_port, "t7: livePort is the timer port");
}

/* 8. Membership edits: extract/move/destroy keep the other sets intact. */
static void test_membership_edits(void) {
    struct cf_loop rl;
    cf_loop_init(&rl);
    int a = cf_loop_add_mode(&rl);
    int b = cf_loop_add_mode(&rl);
    int c = cf_loop_add_mode(&rl);
    check(ipc_port_extract_member(TASK, rl.wake, rl.modes[b].set) == 0, "t8: extract from B");
    check(ipc_port_extract_member(TASK, rl.wake, rl.modes[b].set) == KERN_NOT_IN_SET, "t8: B no longer holds it");
    uint32_t sets[8];
    check(ipc_port_get_pset_names(rl.wake, sets, 8) == 2, "t8: still in A and C");

    struct waiter w;
    waiter_start(&w, rl.modes[c].set, 0);
    uint64_t t = clock_ns();
    cf_wakeup(rl.wake);
    waiter_finish(&w, t, "t8 wake in C after extract from B");

    check(ipc_port_mod_refs(TASK, rl.modes[a].set, MACH_PORT_RIGHT_PORT_SET, -1) == 0, "t8: destroy set A");
    check(ipc_port_get_pset_names(rl.wake, sets, 8) == 1 && sets[0] == rl.modes[c].set,
          "t8: destroying A leaves only C");
    check(ipc_port_move_member(TASK, rl.wake, rl.modes[b].set) == 0, "t8: move_member to B");
    check(ipc_port_get_pset_names(rl.wake, sets, 8) == 1 && sets[0] == rl.modes[b].set,
          "t8: move_member leaves every other set");
    check(ipc_port_move_member(TASK, rl.wake, MACH_PORT_NULL) == 0, "t8: move_member to NULL");
    check(ipc_port_get_pset_names(rl.wake, sets, 8) == 0, "t8: in no set");
}

/* 9. EVFILT_MACHPORT knotes on every set holding the port fire. */
static void test_multi_set_knotes(void) {
    struct cf_loop rl;
    cf_loop_init(&rl);
    int a = cf_loop_add_mode(&rl);
    int b = cf_loop_add_mode(&rl);
    uint64_t wlh = 0x500000000ULL;
    struct kevent_qos_s ch[2];
    struct kevent_qos_s ev[2];
    memset(ch, 0, sizeof ch);
    for (int i = 0; i < 2; i++) {
        ch[i].ident = rl.modes[i == 0 ? a : b].set;
        ch[i].filter = EVFILT_MACHPORT;
        ch[i].flags = EV_ADD | EV_ENABLE;
        ch[i].qos = 4;
    }
    check(kevent_apply_changes(wlh, ch, 2, ev, 2, KEVENT_FLAG_ERROR_EVENTS) == 0, "t9: register two set knotes");
    pthread_mutex_lock(&g_ev_lock);
    g_ev_count = 0;
    pthread_mutex_unlock(&g_ev_lock);
    cf_wakeup(rl.wake);
    int fa = 0, fb = 0;
    pthread_mutex_lock(&g_ev_lock);
    for (int i = 0; i < g_ev_count; i++) {
        if (g_ev_idents[i] == rl.modes[a].set) fa++;
        if (g_ev_idents[i] == rl.modes[b].set) fb++;
    }
    pthread_mutex_unlock(&g_ev_lock);
    check(fa == 1, "t9: knote on the first set fires");
    check(fb == 1, "t9: knote on the second set fires");
    for (int i = 0; i < 2; i++) ch[i].flags = EV_DELETE;
    kevent_apply_changes(wlh, ch, 2, NULL, 0, 0);
}

/* 10. Ping-pong stress: no lost wakeup across 300 block/wake rounds with
 * the sender racing the receiver's sleep. */
struct pp {
    mach_port_name_t wake, set;
    volatile int round;
    int lost;
};
static void *pp_receiver(void *arg) {
    struct pp *p = arg;
    uint8_t buf[512];
    for (int r = 0; r < 300; r++) {
        mach_msg_header_t *h = (mach_msg_header_t *)buf;
        memset(buf, 0, 64);
        int kr = ipc_msg(buf, CF_RCV_OPTS | MACH_RCV_TIMEOUT, 0, sizeof buf, p->set, 200, 0, NULL, 0);
        (void)h;
        if (kr != MACH_MSG_SUCCESS) {
            __atomic_store_n(&p->lost, r + 1, __ATOMIC_RELEASE);
            break;
        }
        __atomic_store_n(&p->round, r + 1, __ATOMIC_RELEASE);
    }
    return NULL;
}
static void test_pingpong(void) {
    struct cf_loop rl;
    cf_loop_init(&rl);
    int d = cf_loop_add_mode(&rl);
    cf_loop_add_mode(&rl);
    struct pp p = { rl.wake, rl.modes[d].set, 0, 0 };
    pthread_t thr;
    assert(pthread_create(&thr, NULL, pp_receiver, &p) == 0);
    for (int r = 0; r < 300; r++) {
        if (r & 1) sched_yield();
        cf_wakeup(p.wake);
        while (__atomic_load_n(&p.round, __ATOMIC_ACQUIRE) <= r) {
            if (__atomic_load_n(&p.lost, __ATOMIC_ACQUIRE)) break;
            sched_yield();
        }
        if (__atomic_load_n(&p.lost, __ATOMIC_ACQUIRE)) break;
    }
    pthread_join(thr, NULL);
    if (p.lost) printf("t10: wakeup lost in round %d\n", p.lost);
    check(p.lost == 0, "t10: no lost wakeup in 300 ping-pong rounds");
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    test_single_mode_wake_after_block();
    test_wake_before_block();
    test_multi_mode_wake();
    test_insert_after_block_with_queued();
    test_insert_after_block_then_send();
    test_timeout_receive_wakes_early();
    test_timer_port_in_set();
    test_membership_edits();
    test_multi_set_knotes();
    test_pingpong();
    printf("runloop_wake_secondary_test: %d checks, %d failures\n", g_checks, g_failures);
    if (g_failures == 0) {
        printf("PASS runloop_wake_secondary_test\n");
        return 0;
    }
    printf("FAIL runloop_wake_secondary_test\n");
    return 1;
}
