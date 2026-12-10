#include "workq.h"
#include "lsk_klock.h"
#include "linux.h"
#include "errno.h"
#include "thread_suspend.h"

enum wq_slot_state {
    WQ_SLOT_FREE = 0,
    WQ_SLOT_IDLE,
    WQ_SLOT_RUNNING
};

struct wq_slot {
    int state;
    int futex;
    int tid;
    uint32_t kport;
    void *self;
    void *stackbottom;
    int has_entered;
    /* Opt-in QoS boost (IOSWINE_WQ_QOS_BOOST); touched only by this worker. */
    int nice_known;
    int nice_cur;

    /* Current / next task */
    uint64_t bound_wlh;
    uint32_t flags;
    int nevents;
    struct kevent_qos_s events[16]; /* M3: was 14; kevent can return up to 16 deferred events */
};

#define WQ_GUARD_SIZE 0x4000
#define WQ_STACK_SIZE 0x100000
#define WQ_MAP_SIZE (WQ_GUARD_SIZE + WQ_STACK_SIZE + 0x4000)

static struct wq_slot g_wq_slots[MAX_WQ_THREADS];

#define MAX_BUSY_WLH 64
static uint64_t g_busy_wlh[MAX_BUSY_WLH];
static int g_busy_wlh_count = 0;

#define WQ_PENDING_MAX 16
/* M10: pending reqthreads batches, each with its own flags. The old single
 * counter + single flags slot lost all but the last batch's flags when two
 * QUEUE_REQTHREADS calls raced with no free slot. FIFO; on overflow the
 * new batch merges into the tail entry (reqs added, tail flags kept). */
struct wq_pending_entry {
    int reqs;
    uint32_t flags;
};
static struct wq_pending_entry g_pending_workq[WQ_PENDING_MAX];
static int g_pending_workq_head = 0;
static int g_pending_workq_tail = 0;
static int g_pending_workq_count = 0;

/* SIGQUIT workqueue accounting per QoS index (1..6): threads requested by
 * QUEUE_REQTHREADS, and how each request was met: an idle worker woken, a
 * new worker spawned, or queued as pending (served later by a returning
 * worker). requested - woken - spawned - served = still owed. */
struct wq_qos_stats { uint32_t requested, woken, spawned, pended, served; };
static struct wq_qos_stats g_wq_stats[8];
static uint32_t g_wq_kevent_dispatched;

struct wq_lock {
    int val;
};
static struct wq_lock g_wq_lock = {0};

/* 0 = unlocked, 1 = locked, 2 = locked with possible sleepers; same
 * algorithm as ipc_lock, so an uncontended release makes no syscall. */
static inline void wq_lock_acquire(struct wq_lock *l) {
    int expected = 0;
    lsk_kenter();
    if (__atomic_compare_exchange_n(&l->val, &expected, 1, 0,
                                    __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
        return;
    }
    while (__atomic_exchange_n(&l->val, 2, __ATOMIC_ACQUIRE) != 0) {
        sys4(SYS_futex, (long)&l->val, FUTEX_WAIT_PRIVATE, 2, 0);
    }
}

static inline void wq_lock_release(struct wq_lock *l) {
    if (__atomic_exchange_n(&l->val, 0, __ATOMIC_RELEASE) == 2) {
        sys3(SYS_futex, (long)&l->val, FUTEX_WAKE_PRIVATE, 1);
    }
    lsk_kexit();
}

void workq_lock(void) {
    wq_lock_acquire(&g_wq_lock);
}

void workq_unlock(void) {
    wq_lock_release(&g_wq_lock);
}

static void *lsk_memcpy(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0; i < n; i++) d[i] = s[i];
    return dst;
}

static void *lsk_memset(void *dst, int val, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    for (size_t i = 0; i < n; i++) d[i] = (uint8_t)val;
    return dst;
}

int workq_is_wlh_busy(uint64_t wlh) {
    for (int i = 0; i < g_busy_wlh_count; i++) {
        if (g_busy_wlh[i] == wlh) return 1;
    }
    return 0;
}

/* XNU kqueue_threadreq_initiate / E9: a request is never silently dropped. Returns 1 if the wlh is now recorded busy (or already was), 0 if the busy table is full and the entry was dropped; callers must not dispatch when it returns 0. */
int workq_set_wlh_busy(uint64_t wlh, int busy) {
    if (wlh == 0) return 1;
    if (busy) {
        if (workq_is_wlh_busy(wlh)) return 1;
        if (g_busy_wlh_count < MAX_BUSY_WLH) {
            g_busy_wlh[g_busy_wlh_count++] = wlh;
            return 1;
        }
        if (g_ipc_trace) {
            kq_print_str("[kq] busy table full wlh=0x");
            kq_print_hex(wlh);
            kq_print_str("\n");
        }
        return 0;
    } else {
        for (int i = 0; i < g_busy_wlh_count; i++) {
            if (g_busy_wlh[i] == wlh) {
                g_busy_wlh[i] = g_busy_wlh[--g_busy_wlh_count];
                break;
            }
        }
        return 1;
    }
}

/* Assembly entry points */
__asm__(
".text\n"
".globl ___iosw_wq_clone\n"
".p2align 2\n"
"___iosw_wq_clone:\n"
"    mov  x8, #220\n" // SYS_clone
"    svc  #0\n"
"    cbz  x0, 1f\n"
"    ret\n"
"1:\n"
"    // Child running on clone stack\n"
"    ldr  x0, [sp, #0]\n"
"    bl   _wq_thread_entry\n"
"    bl   _lsk_thread_exiting\n"
"    mov  x8, #93\n" // SYS_exit
"    mov  x0, #0\n"
"    svc  #0\n"
"    b    .\n"
"\n"
".globl ___iosw_wq_trampoline\n"
".p2align 2\n"
"___iosw_wq_trampoline:\n"
"    // x0 = self, x1 = kport, x2 = stackbottom, x3 = keventlist\n"
"    // w4 = flags, w5 = nevents, x6 = g_wqthread, x7 = new_sp\n"
"    mov  sp, x7\n"
"    br   x6\n"
);

extern long __iosw_wq_clone(unsigned long flags, void *newsp, int *parent_tid, unsigned long tls, int *child_tid);
extern void __iosw_wq_trampoline(void *self, uint32_t kport, void *stackbottom, void *keventlist,
                                 uint32_t flags, int nevents, void *g_wqthread, void *new_sp);

void wq_thread_entry(struct wq_slot *slot);

#ifndef SYS_setpriority
#define SYS_setpriority 140
#endif
#ifndef SYS_getpriority
#define SYS_getpriority 141
#endif

/* Opt-in experiment (092 #7): IOSWINE_WQ_QOS_BOOST=<n>, 1..10, lowers the
 * Linux nice of a worker by n while it runs a USER_INTERACTIVE job and
 * restores the process baseline for any lower QoS. Never realtime, never
 * affinity. If the kernel refuses the boost it is not retried. */
static int g_wq_boost = -1;       /* -1 unread, 0 off, else nice delta */
static int g_wq_base_nice = 100;  /* 100 = not captured yet */

static void wq_apply_qos_nice(struct wq_slot *slot, uint32_t flags) {
    int boost = __atomic_load_n(&g_wq_boost, __ATOMIC_RELAXED);
    if (boost < 0) {
        extern const char *lsk_getenv(const char *name);
        const char *s = lsk_getenv("IOSWINE_WQ_QOS_BOOST");
        boost = 0;
        while (s && *s >= '0' && *s <= '9' && boost <= 10) boost = boost * 10 + (*s++ - '0');
        if (boost > 10) boost = 10;
        __atomic_store_n(&g_wq_boost, boost, __ATOMIC_RELAXED);
    }
    if (!boost && !slot->nice_known) return;
    if (!slot->nice_known) {
        long raw = sys2(SYS_getpriority, 0 /* PRIO_PROCESS */, sys0(SYS_gettid));
        if (raw <= 0) return;
        slot->nice_cur = 20 - (int)raw;
        slot->nice_known = 1;
        int unset = 100;
        /* The first worker to get here has never been boosted. */
        __atomic_compare_exchange_n(&g_wq_base_nice, &unset, slot->nice_cur, 0,
                                    __ATOMIC_RELAXED, __ATOMIC_RELAXED);
    }
    int base = __atomic_load_n(&g_wq_base_nice, __ATOMIC_RELAXED);
    int want = base;
    if (boost && (flags & WQ_FLAG_THREAD_PRIO_QOS) && (flags & 0xff) == 6) {
        want = base - boost;
        if (want < -20) want = -20;
    }
    if (want == slot->nice_cur) return;
    if (sys3(SYS_setpriority, 0 /* PRIO_PROCESS */, sys0(SYS_gettid), want) == 0) {
        slot->nice_cur = want;
    } else if (want < base) {
        __atomic_store_n(&g_wq_boost, 0, __ATOMIC_RELAXED);
    }
}

static void wq_run_task_trampoline(struct wq_slot *slot) {
    /* M3: the stack scratch area below self shifts down by 0x80 (two more
     * 72-byte kevents): keventlist self-0x480, wlh_ptr self-0x488,
     * new_sp self-0x490. The relative spacing is unchanged. */
    void *new_sp = (void *)((uintptr_t)slot->self - 0x490);
    void *keventlist = NULL;

    if (slot->bound_wlh != 0) {
        uint64_t *wlh_ptr = (uint64_t *)((uintptr_t)slot->self - 0x488);
        *wlh_ptr = slot->bound_wlh;
        keventlist = (void *)((uintptr_t)slot->self - 0x480);
        if (slot->nevents > 0) {
            /* Defense in depth: never copy more than the 16-event buffer. */
            int ncopy = slot->nevents > 16 ? 16 : slot->nevents;
            lsk_memcpy(keventlist, slot->events, ncopy * sizeof(struct kevent_qos_s));
        }
    } else {
        uint64_t *wlh_ptr = (uint64_t *)((uintptr_t)slot->self - 0x488);
        *wlh_ptr = 0;
    }

    uint32_t flags = slot->flags;
    if (slot->bound_wlh == 0) {
        /* Defense in depth: a zero handle must never reach
         * __pthread_wqthread as a workloop or kevent task (libdispatch
         * traps on __dispatch_kq_poll with wlh 0). A plain workqueue
         * thread ignores the keventlist, so stripping the bits only
         * drops an invalid workloop task. */
        flags &= ~(WQ_FLAG_THREAD_WORKLOOP | WQ_FLAG_THREAD_KEVENT);
    }
    if (slot->has_entered) {
        flags |= WQ_FLAG_THREAD_REUSE;
    } else {
        flags |= WQ_FLAG_THREAD_TSD_BASE_SET;
        flags &= ~WQ_FLAG_THREAD_REUSE;
        slot->has_entered = 1;
    }
    wq_apply_qos_nice(slot, flags);

    if (g_ipc_trace) {
        kq_print_str("[kq] wq_trampoline: slot=");
        kq_print_uint((uint64_t)(slot - g_wq_slots));
        kq_print_str(" self=0x");
        kq_print_hex((uint64_t)slot->self);
        kq_print_str(" wlh=0x");
        kq_print_hex(slot->bound_wlh);
        kq_print_str(" flags=0x");
        kq_print_hex(flags);
        kq_print_str(" nevents=");
        kq_print_int(slot->nevents);
        kq_print_str("\n");
    }

    void *wq_fn = workq_get_wqthread();
    __iosw_wq_trampoline(slot->self, slot->kport, slot->stackbottom,
                         keventlist, flags, slot->nevents,
                         wq_fn, new_sp);
    /* Never returns */
}

static int wq_spawn_worker(struct wq_slot *slot) {
    /* Guard 16K + Stack 1M + pthread_t 16K. libpthread derives the bounds
     * JSC StackBounds reads as [stackbottom, self), so they match exactly. */
    void *base = sys_mmap(0, WQ_MAP_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if ((long)base <= 0) {
        return -1;
    }

    /* Guard page */
    if (sys_mprotect(base, WQ_GUARD_SIZE, PROT_NONE) < 0) {
        sys_munmap(base, WQ_MAP_SIZE);
        return -1;
    }

    slot->stackbottom = (void *)((uintptr_t)base + WQ_GUARD_SIZE);
    slot->self = (void *)((uintptr_t)base + WQ_GUARD_SIZE + WQ_STACK_SIZE);
    slot->state = WQ_SLOT_RUNNING;
    slot->has_entered = 0;
    slot->nice_known = 0;

    extern uint32_t ipc_port_allocate_thread(void);
    slot->kport = ipc_port_allocate_thread();

    /* Zero pthread_t and initialize TSD */
    lsk_memset(slot->self, 0, 0x4000);
    uint64_t tsd_base = (uint64_t)slot->self + 0xe0;
    *(uint64_t *)tsd_base = (uint64_t)slot->self; /* slot 0: self */
    *(uint32_t *)(tsd_base + 24) = slot->kport;   /* slot 3: mach_thread_self */

    /* M3: clone_sp shifts with the enlarged keventlist (self-0x4A0), so the
     * clone's initial stack does not overlap it. */
    void *clone_sp = (void *)((uintptr_t)slot->self - 0x4A0);
    *(uint64_t *)clone_sp = (uint64_t)slot;

    int *tid_loc = (int *)((uintptr_t)slot->self + 216);
    extern void *g_wqthread;
    uintptr_t start = (uintptr_t)g_wqthread;
    __asm__ volatile("xpaci %0" : "+r"(start));
    long ret = lsk_thread_clone(__iosw_wq_clone, clone_sp, tid_loc, tsd_base, slot->kport,
                                slot->self, (void *)start, (void *)slot->bound_wlh, slot->flags);
    if (ret < 0) {
        slot->state = WQ_SLOT_FREE;
        sys_munmap(base, WQ_MAP_SIZE);
        return -1;
    }
    return 0;
}

void wq_thread_entry(struct wq_slot *slot) {
    lsk_thread_child_unblock();
    lsk_thread_setup_altstack();
    slot->tid = (int)sys0(SYS_gettid);
    uint64_t tsd_base = (uint64_t)slot->self + 0xe0;
    __asm__ volatile("msr tpidr_el0, %0" :: "r"(tsd_base));

    wq_run_task_trampoline(slot);
}

int workq_dispatch_kevent(uint64_t wlh, const struct kevent_qos_s *ev, int nevents, int qos) {
    wq_lock_acquire(&g_wq_lock);

    /* A zero handle is not a workloop. Dispatching it would build a
     * WORKLOOP worker with bound_wlh 0, and the trampoline would hand
     * __pthread_wqthread wlh 0; libdispatch then calls __dispatch_kq_poll
     * with wlh 0 and traps (BUG IN LIBDISPATCH: Invalid wlh). Drop it:
     * there is no workloop to drain. */
    if (wlh == 0) {
        wq_lock_release(&g_wq_lock);
        return 0;
    }

    /* XNU filt_wlprocess: an owned workloop is drained by its owner, never by a new servicer. The event stays active on its knote for the owner to collect. */
    if (wlh != DISPATCH_WLH_ANON && wlh != 0 && kevent_wl_owner_locked(wlh) != 0) {
        if (g_ipc_trace) {
            kq_print_str("[kq] dispatch_kevent: wlh=0x");
            kq_print_hex(wlh);
            kq_print_str(" OWNED\n");
        }
        wq_lock_release(&g_wq_lock);
        return 0;
    }

    if (workq_is_wlh_busy(wlh)) {
        if (g_ipc_trace) {
            kq_print_str("[kq] dispatch_kevent: wlh=0x");
            kq_print_hex(wlh);
            kq_print_str(" BUSY\n");
        }
        wq_lock_release(&g_wq_lock);
        return 0;
    }

    struct wq_slot *slot = NULL;
    for (int i = 0; i < MAX_WQ_THREADS; i++) {
        if (g_wq_slots[i].state == WQ_SLOT_IDLE) {
            slot = &g_wq_slots[i];
            break;
        }
    }

    if (!slot) {
        for (int i = 0; i < MAX_WQ_THREADS; i++) {
            if (g_wq_slots[i].state == WQ_SLOT_FREE) {
                slot = &g_wq_slots[i];
                break;
            }
        }
        if (slot) {
            if (!workq_set_wlh_busy(wlh, 1)) {
                wq_lock_release(&g_wq_lock);
                return 0;
            }
            slot->bound_wlh = wlh;
            /* M3: clamp to the 16-event buffer; kevent never returns more. */
            slot->nevents = nevents > 16 ? 16 : nevents;
            for (int k = 0; k < slot->nevents; k++) {
                slot->events[k] = ev[k];
            }
            if (wlh == DISPATCH_WLH_ANON) {
                slot->flags = WQ_FLAG_THREAD_KEVENT | WQ_FLAG_THREAD_EVENT_MANAGER |
                              WQ_FLAG_THREAD_NEWSPI | WQ_FLAG_THREAD_PRIO_QOS |
                              workq_decode_qos(qos, 6);
            } else {
                slot->flags = WQ_FLAG_THREAD_WORKLOOP | WQ_FLAG_THREAD_NEWSPI |
                              WQ_FLAG_THREAD_PRIO_QOS |
                              workq_decode_qos(qos, 4);
            }
            if (g_ipc_trace) {
                kq_print_str("[kq] dispatch_kevent: spawn worker wlh=0x");
                kq_print_hex(wlh);
                kq_print_str(" nevents=");
                kq_print_uint(nevents);
                kq_print_str(" flags=0x");
                kq_print_hex(slot->flags);
                kq_print_str("\n");
            }
            int r = wq_spawn_worker(slot);
            if (r < 0) workq_set_wlh_busy(wlh, 0);
            wq_lock_release(&g_wq_lock);
            return r == 0 ? 1 : -1;
        }
        if (g_ipc_trace) {
            kq_print_str("[kq] dispatch_kevent: NO SLOTS for wlh=0x");
            kq_print_hex(wlh);
            kq_print_str("\n");
        }
        wq_lock_release(&g_wq_lock);
        return 0;
    }

    if (!workq_set_wlh_busy(wlh, 1)) {
        wq_lock_release(&g_wq_lock);
        return 0;
    }
    slot->state = WQ_SLOT_RUNNING;
    slot->bound_wlh = wlh;
    /* M3: clamp to the 16-event buffer; kevent never returns more. */
    slot->nevents = nevents > 16 ? 16 : nevents;
    for (int k = 0; k < slot->nevents; k++) {
        slot->events[k] = ev[k];
    }
    if (wlh == DISPATCH_WLH_ANON) {
        slot->flags = WQ_FLAG_THREAD_KEVENT | WQ_FLAG_THREAD_EVENT_MANAGER |
                      WQ_FLAG_THREAD_NEWSPI | WQ_FLAG_THREAD_PRIO_QOS |
                      workq_decode_qos(qos, 6);
    } else {
        slot->flags = WQ_FLAG_THREAD_WORKLOOP | WQ_FLAG_THREAD_NEWSPI |
                      WQ_FLAG_THREAD_PRIO_QOS |
                      workq_decode_qos(qos, 4);
    }

    if (g_ipc_trace) {
        kq_print_str("[kq] dispatch_kevent: wake idle slot wlh=0x");
        kq_print_hex(wlh);
        kq_print_str(" nevents=");
        kq_print_uint(nevents);
        kq_print_str(" flags=0x");
        kq_print_hex(slot->flags);
        kq_print_str("\n");
    }

    __atomic_store_n(&slot->futex, 1, __ATOMIC_RELEASE);
    sys3(SYS_futex, (long)&slot->futex, FUTEX_WAKE_PRIVATE, 1);
    g_wq_kevent_dispatched++;
    wq_lock_release(&g_wq_lock);
    return 1;
}

void workq_reqthreads(int numthreads, uint32_t prio, int cooperative) {
    wq_lock_acquire(&g_wq_lock);

    int qos = 4;
    if (prio & 0x3f00) {
        qos = __builtin_ctz((prio & 0x3f00) >> 8) + 1;
    }
    if (numthreads > 0) g_wq_stats[qos & 7].requested += (uint32_t)numthreads;

    uint32_t base_flags = WQ_FLAG_THREAD_NEWSPI | WQ_FLAG_THREAD_PRIO_QOS | qos;
    if (prio & 0x80000000) base_flags |= WQ_FLAG_THREAD_OVERCOMMIT;
    if (cooperative) base_flags |= WQ_FLAG_THREAD_COOPERATIVE;

    if (g_ipc_trace) {
        kq_print_str("[kq] reqthreads: num=");
        kq_print_uint(numthreads);
        kq_print_str(" prio=0x");
        kq_print_hex(prio);
        kq_print_str(" qos=");
        kq_print_uint(qos);
        kq_print_str("\n");
    }

    while (numthreads > 0) {
        struct wq_slot *slot = NULL;
        for (int i = 0; i < MAX_WQ_THREADS; i++) {
            if (g_wq_slots[i].state == WQ_SLOT_IDLE) {
                slot = &g_wq_slots[i];
                break;
            }
        }
        if (slot) {
            slot->state = WQ_SLOT_RUNNING;
            slot->bound_wlh = 0;
            slot->nevents = 0;
            slot->flags = base_flags;
            __atomic_store_n(&slot->futex, 1, __ATOMIC_RELEASE);
            sys3(SYS_futex, (long)&slot->futex, FUTEX_WAKE_PRIVATE, 1);
            numthreads--;
            g_wq_stats[qos & 7].woken++;
            continue;
        }

        for (int i = 0; i < MAX_WQ_THREADS; i++) {
            if (g_wq_slots[i].state == WQ_SLOT_FREE) {
                slot = &g_wq_slots[i];
                break;
            }
        }
        if (slot) {
            slot->bound_wlh = 0;
            slot->nevents = 0;
            slot->flags = base_flags;
            if (wq_spawn_worker(slot) == 0) {
                numthreads--;
                g_wq_stats[qos & 7].spawned++;
                /* Let other lock users in between cold spawns; the next
                 * iteration rescans the slots from scratch. */
                if (numthreads > 0) {
                    wq_lock_release(&g_wq_lock);
                    wq_lock_acquire(&g_wq_lock);
                }
                continue;
            }
            /* Spawn failed: fall through to queue remaining requests instead of dropping work. */
        }

        /* M10: queue this batch with its own flags (see globals above). */
        g_wq_stats[qos & 7].pended += (uint32_t)numthreads;
        if (g_pending_workq_count < WQ_PENDING_MAX) {
            int idx = g_pending_workq_tail;
            g_pending_workq[idx].reqs = numthreads;
            g_pending_workq[idx].flags = base_flags;
            g_pending_workq_tail = (g_pending_workq_tail + 1) % WQ_PENDING_MAX;
            g_pending_workq_count++;
        } else {
            int idx = (g_pending_workq_tail + WQ_PENDING_MAX - 1) % WQ_PENDING_MAX;
            g_pending_workq[idx].reqs += numthreads;
        }
        break;
    }

    wq_lock_release(&g_wq_lock);
}

static struct wq_slot *wq_get_current_slot(void) {
    uint64_t tsd = 0;
    __asm__ volatile("mrs %0, tpidr_el0" : "=r"(tsd));
    void *self = (void *)(tsd - 0xe0);
    struct wq_slot *found = NULL;
    wq_lock_acquire(&g_wq_lock);
    for (int i = 0; i < MAX_WQ_THREADS; i++) {
        if (g_wq_slots[i].state != WQ_SLOT_FREE && g_wq_slots[i].self == self) {
            found = &g_wq_slots[i];
            break;
        }
    }
    wq_lock_release(&g_wq_lock);
    return found;
}

int lsk_workq_open(void) __asm__("___workq_open");
int lsk_workq_open(void) {
    /* Slots and busy handles start zeroed in BSS. Never clear a table
     * here: a concurrent setup or dispatch may already have populated it. */
    kevent_init();
    return 0;
}

int lsk_workq_kernreturn(int options, void *item, int affinity, int prio) __asm__("___workq_kernreturn");
int lsk_workq_kernreturn(int options, void *item, int affinity, int prio) {
    if (g_ipc_trace) {
        kq_print_str("[kq] kernreturn: opt=0x");
        kq_print_hex(options);
        kq_print_str(" item=0x");
        kq_print_hex((uint64_t)item);
        kq_print_str(" aff=");
        kq_print_int(affinity);
        kq_print_str(" prio=0x");
        kq_print_hex((uint32_t)prio);
        kq_print_str("\n");
    }

    if (options == WQOPS_SETUP_DISPATCH) {
        kevent_init();
        return 0;
    }
    if (options == WQOPS_SET_EVENT_MANAGER_PRIORITY) {
        return 0;
    }
    if (options == WQOPS_SHOULD_NARROW) {
        return 0;
    }
    if (options == WQOPS_QUEUE_REQTHREADS) {
        workq_reqthreads(affinity, (uint32_t)prio, 0);
        return 0;
    }
    if (options == WQOPS_QUEUE_REQTHREADS2) {
        workq_reqthreads(affinity, (uint32_t)prio, 1);
        return 0;
    }

    /* Thread returns: 0x04, 0x40, 0x100 */
    struct wq_slot *slot = wq_get_current_slot();
    if (!slot) {
        return 0;
    }

    if (options == WQOPS_THREAD_KEVENT_RETURN) {
        if (affinity > 0 && item != NULL) {
            kevent_apply_changes(DISPATCH_WLH_ANON, (const struct kevent_qos_s *)item, affinity, NULL, 0, 0);
        }
        wq_lock_acquire(&g_wq_lock);
        workq_set_wlh_busy(DISPATCH_WLH_ANON, 0);
        slot->bound_wlh = 0;
        wq_lock_release(&g_wq_lock);
    } else if (options == WQOPS_THREAD_WORKLOOP_RETURN) {
        uint64_t bound_wlh = slot->bound_wlh;
        if (affinity > 0 && item != NULL) {
            kevent_apply_changes(bound_wlh, (const struct kevent_qos_s *)item, affinity, NULL, 0, 0);
        }
        /* XNU workq_thread_return / kqworkloop_end_processing: the return unbinds the servicer (busy clear below). It does NOT clear the workloop's active state or its owner from dq_state; ownership is released only via NOTE_WL_END_OWNERSHIP in the deferred changelist above, and servicers are never owners. */
        wq_lock_acquire(&g_wq_lock);
        workq_set_wlh_busy(bound_wlh, 0);
        slot->bound_wlh = 0;
        wq_lock_release(&g_wq_lock);
        /* If a sync waiter is still blocked on this workloop now that the servicer is done, hand it ownership (backstop; libdispatch normally sends SYNC_WAKE, in which case this is a no-op). */
        kevent_workloop_wake_waiter(bound_wlh);
    } else {
        /* WQOPS_THREAD_RETURN (0x04) */
        uint64_t bound_wlh = slot->bound_wlh;
        wq_lock_acquire(&g_wq_lock);
        if (slot->bound_wlh != 0) {
            workq_set_wlh_busy(slot->bound_wlh, 0);
            slot->bound_wlh = 0;
        }
        wq_lock_release(&g_wq_lock);
        /* A servicer that returns via the plain path still releases its
         * waiters: without this, a sync waiter blocked on the bound
         * workloop would never be handed ownership (the WORKLOOP_RETURN
         * backstop above never runs for this return). Plain threads have
         * bound_wlh 0, so the backstop is a no-op for them. */
        if (bound_wlh != 0) kevent_workloop_wake_waiter(bound_wlh);
    }

    /* Loop: check for next work or park */
    while (1) {
        /* 1. Check if any kevent work is ready */
        uint64_t next_wlh = 0;
        int next_qos = 4;
        int nev = kevent_get_next_ready(&next_wlh, slot->events, 16, &next_qos);
        /* Defense in depth with kevent_get_next_ready (which now guarantees out_wlh == 0 when it returns 0): never hand __pthread_wqthread a workloop entry with zero events. libdispatch's __dispatch_workloop_worker_thread assumes nevents >= 1. */
        if (next_wlh != 0 && nev > 0) {
            wq_lock_acquire(&g_wq_lock);
            slot->state = WQ_SLOT_RUNNING;
            slot->bound_wlh = next_wlh;
            slot->nevents = nev;
            if (next_wlh == DISPATCH_WLH_ANON) {
                slot->flags = WQ_FLAG_THREAD_KEVENT | WQ_FLAG_THREAD_EVENT_MANAGER |
                              WQ_FLAG_THREAD_NEWSPI | WQ_FLAG_THREAD_PRIO_QOS |
                              workq_decode_qos(next_qos, 6);
            } else {
                slot->flags = WQ_FLAG_THREAD_WORKLOOP | WQ_FLAG_THREAD_NEWSPI |
                              WQ_FLAG_THREAD_PRIO_QOS |
                              workq_decode_qos(next_qos, 4);
            }
            wq_lock_release(&g_wq_lock);

            if (g_ipc_trace) {
                kq_print_str("[kq] kernreturn: immediate reuse wlh=0x");
                kq_print_hex(next_wlh);
                kq_print_str(" nevents=");
                kq_print_int(nev);
                kq_print_str("\n");
            }
            wq_run_task_trampoline(slot);
        }

        wq_lock_acquire(&g_wq_lock);

        /* 2. Check if pending workq requests exist (M10: per-batch flags) */
        if (g_pending_workq_count > 0) {
            struct wq_pending_entry *pe = &g_pending_workq[g_pending_workq_head];
            uint32_t pflags = pe->flags;
            g_wq_stats[pflags & 7].served++;
            pe->reqs--;
            if (pe->reqs <= 0) {
                g_pending_workq_head = (g_pending_workq_head + 1) % WQ_PENDING_MAX;
                g_pending_workq_count--;
            }
            slot->state = WQ_SLOT_RUNNING;
            slot->bound_wlh = 0;
            slot->nevents = 0;
            slot->flags = pflags;
            wq_lock_release(&g_wq_lock);
            wq_run_task_trampoline(slot);
        }

        /* 3. Park */
        slot->state = WQ_SLOT_IDLE;
        slot->bound_wlh = 0;
        slot->nevents = 0;
        slot->flags = 0;
        __atomic_store_n(&slot->futex, 0, __ATOMIC_RELEASE);
        wq_lock_release(&g_wq_lock);

        while (__atomic_load_n(&slot->futex, __ATOMIC_ACQUIRE) == 0) {
            sys4(SYS_futex, (long)&slot->futex, FUTEX_WAIT_PRIVATE, 0, 0);
        }
        __atomic_store_n(&slot->futex, 0, __ATOMIC_RELEASE);

        /* Woken up with assigned task in slot (already set to RUNNING by waker) */
        wq_run_task_trampoline(slot);
    }
    return 0;
}

/* SIGQUIT summary, lock-free (racy reads are fine for a diagnostic). */
static void wq_line_str(char *buf, size_t *n, const char *s) {
    while (*s && *n < 255) buf[(*n)++] = *s++;
}
static void wq_line_dec(char *buf, size_t *n, uint64_t v) {
    char tmp[20];
    int k = 0;
    do { tmp[k++] = (char)('0' + v % 10); v /= 10; } while (v && k < 20);
    while (k && *n < 255) buf[(*n)++] = tmp[--k];
}
void workq_dump_summary(void) {
    char buf[256];
    size_t n = 0;
    unsigned idle = 0, running = 0, running_qos[8] = {0};
    for (int i = 0; i < MAX_WQ_THREADS; i++) {
        int st = __atomic_load_n(&g_wq_slots[i].state, __ATOMIC_RELAXED);
        if (st == WQ_SLOT_IDLE) idle++;
        if (st == WQ_SLOT_RUNNING) {
            running++;
            running_qos[g_wq_slots[i].flags & 7]++;
        }
    }
    int pending_reqs = 0;
    for (int i = 0, k = g_pending_workq_head; i < g_pending_workq_count && i < WQ_PENDING_MAX; i++, k = (k + 1) % WQ_PENDING_MAX)
        pending_reqs += g_pending_workq[k].reqs;
    wq_line_str(buf, &n, "[lsk WORKQ] running=");
    wq_line_dec(buf, &n, running);
    wq_line_str(buf, &n, " idle=");
    wq_line_dec(buf, &n, idle);
    wq_line_str(buf, &n, " max=");
    wq_line_dec(buf, &n, MAX_WQ_THREADS);
    wq_line_str(buf, &n, " pending_batches=");
    wq_line_dec(buf, &n, (uint64_t)g_pending_workq_count);
    wq_line_str(buf, &n, " pending_reqs=");
    wq_line_dec(buf, &n, (uint64_t)(pending_reqs > 0 ? pending_reqs : 0));
    wq_line_str(buf, &n, " busy_wlh=");
    wq_line_dec(buf, &n, (uint64_t)g_busy_wlh_count);
    wq_line_str(buf, &n, " kevent_dispatched=");
    wq_line_dec(buf, &n, g_wq_kevent_dispatched);
    wq_line_str(buf, &n, "\n");
    sys_write(2, buf, n);
    for (unsigned q = 0; q < 8; q++) {
        const struct wq_qos_stats *st = &g_wq_stats[q];
        if (!st->requested && !running_qos[q]) continue;
        n = 0;
        wq_line_str(buf, &n, "[lsk WORKQ]   qos=");
        wq_line_dec(buf, &n, q);
        wq_line_str(buf, &n, " requested=");
        wq_line_dec(buf, &n, st->requested);
        wq_line_str(buf, &n, " woken=");
        wq_line_dec(buf, &n, st->woken);
        wq_line_str(buf, &n, " spawned=");
        wq_line_dec(buf, &n, st->spawned);
        wq_line_str(buf, &n, " pended=");
        wq_line_dec(buf, &n, st->pended);
        wq_line_str(buf, &n, " served=");
        wq_line_dec(buf, &n, st->served);
        wq_line_str(buf, &n, " running=");
        wq_line_dec(buf, &n, running_qos[q]);
        wq_line_str(buf, &n, "\n");
        sys_write(2, buf, n);
    }
}

void workq_dump_state(void) {
    kq_print_str("[workq slots]\n");
    for (int i = 0; i < MAX_WQ_THREADS; i++) {
        if (g_wq_slots[i].state != WQ_SLOT_FREE) {
            kq_print_str("  slot ");
            kq_print_int(i);
            kq_print_str(" state=");
            kq_print_int(g_wq_slots[i].state);
            kq_print_str(" tid=");
            kq_print_int(g_wq_slots[i].tid);
            kq_print_str(" wlh=0x");
            kq_print_hex(g_wq_slots[i].bound_wlh);
            kq_print_str(" flags=0x");
            kq_print_hex(g_wq_slots[i].flags);
            kq_print_str("\n");
        }
    }
}
