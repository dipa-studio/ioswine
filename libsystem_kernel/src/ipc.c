#ifdef __linux__
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
extern long syscall(long number, ...);
#endif
#include "ipc.h"
#include "lsk_klock.h"
#include "thread_suspend.h"
#include "launchd.h"
#include "trust_bridge.h"
#include "bks.h"
#include "hidsys.h"
#include "svchost.h"
#ifdef __linux__
#pragma weak svchost_lookup_port /* standalone host IPC fixtures omit the registry */
#endif
#include "notifyd.h"
#include "iosurface.h"
#include "ipc_relay_io.h"
#include "linux.h"
#ifndef SYS_fcntl /* The host syscall shim does not implement fcntl. */
#include <fcntl.h>
#endif
#include <stdint.h>
#include <stddef.h>

#ifdef __linux__
static long ipc_raw_eventfd2(unsigned initval, int flags) {
    int r = eventfd(initval, flags);
    return r < 0 ? -(long)errno : (long)r;
}
static long ipc_raw_read(int fd, void *buf, size_t n) {
    ssize_t r = read(fd, buf, n);
    return r < 0 ? -(long)errno : (long)r;
}
static long ipc_raw_write(int fd, const void *buf, size_t n) {
    ssize_t r = write(fd, buf, n);
    return r < 0 ? -(long)errno : (long)r;
}
static long ipc_raw_ppoll(int fd, short events, short *revents_out, const long *timeout_sec_nsec) {
    struct pollfd pfd = { .fd = fd, .events = events, .revents = 0 };
    struct timespec ts;
    const struct timespec *tsp = NULL;
    if (timeout_sec_nsec) {
        ts.tv_sec = timeout_sec_nsec[0];
        ts.tv_nsec = timeout_sec_nsec[1];
        tsp = &ts;
    }
#if defined(__x86_64__)
    long r = syscall(271 /* __NR_ppoll */, &pfd, (unsigned long)1, tsp, NULL, (size_t)8);
#elif defined(__aarch64__)
    long r = syscall(73 /* __NR_ppoll */, &pfd, (unsigned long)1, tsp, NULL, (size_t)8);
#else
    int r = ppoll(&pfd, 1, tsp, NULL);
#endif
    if (revents_out) *revents_out = pfd.revents;
    return r < 0 ? -(long)errno : r;
}
static long ipc_raw_clock_mono(long *sec_out, long *nsec_out) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) < 0) return -(long)errno;
    *sec_out = (long)ts.tv_sec;
    *nsec_out = (long)ts.tv_nsec;
    return 0;
}
static int ipc_raw_mem_backing_size(int fd, uint64_t *size_out) {
    long seals = fcntl(fd, 1034 /* F_GET_SEALS */);
    if (seals < 0) return 0;
    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size < 0) return 0;
    *size_out = (uint64_t)st.st_size;
    return 1;
}
static int ipc_raw_is_eventfd(int fd) {
    struct stat st;
    if (fstat(fd, &st) || (st.st_mode & S_IFMT) != 0) return 0;
    int fl = fcntl(fd, F_GETFL);
    if (fl < 0 || (fl & O_ACCMODE) != O_RDWR) return 0;
    if (!(fl & O_NONBLOCK) && fcntl(fd, F_SETFL, fl | O_NONBLOCK) < 0) return 0;
    uint64_t zero = 0;
    long n;
    do { n = ipc_raw_write(fd, &zero, sizeof(zero)); } while (n == -4);
    return n == (long)sizeof(zero);
}
#else
#ifndef SYS_eventfd2
#define SYS_eventfd2 19
#endif
static long ipc_raw_eventfd2(unsigned initval, int flags) {
    return sys2(SYS_eventfd2, initval, flags);
}
static long ipc_raw_read(int fd, void *buf, size_t n) {
    return sys3(SYS_read, fd, (long)buf, (long)n);
}
static long ipc_raw_write(int fd, const void *buf, size_t n) {
    return sys3(SYS_write, fd, (long)buf, (long)n);
}
static long ipc_raw_ppoll(int fd, short events, short *revents_out, const long *timeout_sec_nsec) {
    struct { int fd; short events, revents; } pfd = { fd, events, 0 };
    struct { long tv_sec, tv_nsec; } ts;
    const void *tsp = NULL;
    if (timeout_sec_nsec) {
        ts.tv_sec = timeout_sec_nsec[0];
        ts.tv_nsec = timeout_sec_nsec[1];
        tsp = &ts;
    }
    long r = sys5(SYS_ppoll, (long)&pfd, 1, (long)tsp, 0, 8);
    if (revents_out) *revents_out = pfd.revents;
    return r;
}
static long ipc_raw_clock_mono(long *sec_out, long *nsec_out) {
    struct { long tv_sec, tv_nsec; } ts;
    long r = sys2(SYS_clock_gettime, 1 /* CLOCK_MONOTONIC */, (long)&ts);
    if (r < 0) return r;
    *sec_out = ts.tv_sec;
    *nsec_out = ts.tv_nsec;
    return 0;
}
static int ipc_raw_mem_backing_size(int fd, uint64_t *size_out) {
    long seals = sys3(SYS_fcntl, fd, 1034 /* F_GET_SEALS */, 0);
    if (seals < 0) return 0;
    struct { uint64_t dev, ino; uint32_t mode, links, uid, gid; uint64_t rdev, pad; int64_t size; uint64_t rest[9]; } st;
    if (sys2(SYS_fstat, fd, (long)&st) < 0 || (st.mode & 0170000u) != 0100000u || st.size < 0) return 0;
    *size_out = (uint64_t)st.size;
    return 1;
}
static int ipc_raw_is_eventfd(int fd) {
    struct { uint64_t dev, ino; uint32_t mode, links, uid, gid; uint64_t rdev, pad; int64_t size; uint64_t rest[9]; } st;
    if (sys2(SYS_fstat, fd, (long)&st) < 0 || (st.mode & 0170000u) != 0) return 0;
    long fl = sys3(SYS_fcntl, fd, 3 /* F_GETFL */, 0);
    if (fl < 0 || (fl & 3) != 2 /* O_RDWR */) return 0;
    if (!(fl & 04000 /* O_NONBLOCK */) && sys3(SYS_fcntl, fd, 4 /* F_SETFL */, fl | 04000) < 0) return 0;
    uint64_t zero = 0;
    long n;
    do { n = ipc_raw_write(fd, &zero, sizeof(zero)); } while (n == -4);
    return n == (long)sizeof(zero);
}
#endif

/* memcpy, declared manually (freestanding; same pattern as
 * present.c). The OOL descriptor address copies are the only users. */
void *memcpy(void *dst, const void *src, size_t n);

extern uint64_t mach_absolute_time(void) __asm__("_mach_absolute_time");
struct mach_timebase_info {
    uint32_t numer;
    uint32_t denom;
};
extern int mach_timebase_info(struct mach_timebase_info *info) __asm__("_mach_timebase_info");
extern int mach_vm_allocate(uint32_t target, uint64_t *address, uint64_t size, int flags) __asm__("_mach_vm_allocate");
extern int mach_vm_deallocate(uint32_t target, uint64_t address, uint64_t size) __asm__("_mach_vm_deallocate");

/* Futex-based Mutex */
typedef struct {
    uint32_t val;
} ipc_mutex_t;

static ipc_mutex_t g_ipc_lock = {0};
static uint32_t g_ipc_generation = 1;
int g_ipc_trace = 0;
static ipc_enqueue_hook_t g_enqueue_hook = NULL;
static volatile int g_svc_pump_pending;

/* Forward declaration for the trace helper (defined below). */
static void ipc_print_str(const char *s);

/* Deferred enqueue-hook queue (M7). The hook (kevent_machport_notify) takes
 * kq_lock then wq_lock, and wq_spawn_worker takes ipc_lock, so calling the
 * hook while holding ipc_lock is a self-deadlock (ipc_lock -> kq_lock ->
 * wq_lock -> ipc_lock), and the reverse order (kq_lock -> ipc_lock in
 * kevent_apply_changes) makes it an AB-BA inversion. Hook notifications are
 * therefore queued under ipc_lock and fired from ipc_unlock, after the lock
 * is released. The drain is iterative and reentrancy-guarded, so a hook
 * that re-enters ipc_unlock (via wq_spawn_worker -> ipc_port_allocate_thread)
 * cannot recurse. */
#define IPC_PENDING_HOOK_MAX 128
static struct {
    mach_port_name_t name;
    uint32_t size;
} g_pending_hooks[IPC_PENDING_HOOK_MAX];
static uint32_t g_pending_hook_head = 0;
static uint32_t g_pending_hook_tail = 0;
static uint32_t g_pending_hook_count = 0;
static uint32_t g_pending_hook_dropped = 0;
static int g_hook_draining = 0; /* protected by ipc_lock, like the queue */

void ipc_set_enqueue_hook(ipc_enqueue_hook_t hook) {
    __atomic_store_n(&g_enqueue_hook, hook, __ATOMIC_RELEASE);
}

/* 3-state futex mutex: 0 = unlocked, 1 = locked uncontended, 2 = locked
 * contended (waiters may be sleeping). Avoids FUTEX_WAKE on uncontended
 * releases while preserving lost-wakeup freedom across concurrent waiters. */
void ipc_lock(void) {
    uint32_t expected = 0;
    lsk_kenter();
    if (__atomic_compare_exchange_n(&g_ipc_lock.val, &expected, 1, 0,
                                    __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
        return;
    }
    while (__atomic_exchange_n(&g_ipc_lock.val, 2, __ATOMIC_ACQUIRE) != 0) {
        sys4(SYS_futex, (long)&g_ipc_lock.val, FUTEX_WAIT_PRIVATE, 2, 0);
    }
}

/* Plain release with no hook drain. Used by ipc_port_has_receive_right and
 * ipc_port_peek_size, which kevent_apply_changes calls while holding
 * kq_lock: draining there would take kq_lock again (non-recursive) and
 * deadlock. Skipping the drain there loses nothing: every enqueue is
 * followed by a draining ipc_unlock in the enqueueing thread. */
static inline void ipc_unlock_raw(void) {
    if (__atomic_exchange_n(&g_ipc_lock.val, 0, __ATOMIC_RELEASE) == 2) {
        sys3(SYS_futex, (long)&g_ipc_lock.val, FUTEX_WAKE_PRIVATE, 1);
    }
    lsk_kexit();
}

/* Queue a hook notification for delivery after ipc_unlock. Call with
 * ipc_lock held. */
static void ipc_enqueue_hook_deferred(mach_port_name_t name, uint32_t size) {
    if (!__atomic_load_n(&g_enqueue_hook, __ATOMIC_ACQUIRE) || name == MACH_PORT_NULL) return;
    if (g_pending_hook_count < IPC_PENDING_HOOK_MAX) {
        g_pending_hooks[g_pending_hook_tail].name = name;
        g_pending_hooks[g_pending_hook_tail].size = size;
        g_pending_hook_tail = (g_pending_hook_tail + 1) % IPC_PENDING_HOOK_MAX;
        g_pending_hook_count++;
    } else {
        /* Overflow: drop the notification. The futex wake (ipc_notify_all)
         * still fires, so futex-blocked receivers are unaffected; only a
         * knote-driven receiver could miss this one notify, and the next
         * message's notify wakes it. This needs >128 hook calls under a
         * single ipc_lock hold, which no send path does. */
        g_pending_hook_dropped++;
        if (g_ipc_trace) ipc_print_str("[ipc] hook queue full, dropped\n");
    }
}

/* Claim the FIFO before releasing ipc_lock. Otherwise a worker allocating
 * its thread port under kq_lock or wq_lock can steal the pending callbacks
 * on its own ipc_unlock and re-enter a lock it already holds. */
static void ipc_drain_pending_hooks_and_unlock(void) {
    g_hook_draining = 1;
    do {
        /* Snapshot the queue under ipc_lock, then fire the hooks with no
         * lock held. */
        struct {
            mach_port_name_t name;
            uint32_t size;
        } snap[IPC_PENDING_HOOK_MAX];
        uint32_t n = 0;
        while (g_pending_hook_count > 0 && n < IPC_PENDING_HOOK_MAX) {
            snap[n].name = g_pending_hooks[g_pending_hook_head].name;
            snap[n].size = g_pending_hooks[g_pending_hook_head].size;
            g_pending_hook_head = (g_pending_hook_head + 1) % IPC_PENDING_HOOK_MAX;
            g_pending_hook_count--;
            n++;
        }
        ipc_unlock_raw();
        for (uint32_t i = 0; i < n; i++) {
            ipc_enqueue_hook_t hook = __atomic_load_n(&g_enqueue_hook, __ATOMIC_ACQUIRE);
            if (hook) hook(snap[i].name, snap[i].size);
        }
        ipc_lock();
    } while (g_pending_hook_count);
    g_hook_draining = 0;
    ipc_unlock_raw();
}

void ipc_unlock(void) {
    if (g_pending_hook_count && !g_hook_draining) {
        ipc_drain_pending_hooks_and_unlock();
    } else {
        ipc_unlock_raw();
    }
}

static inline void ipc_notify_all(void) {
    __atomic_fetch_add(&g_ipc_generation, 1, __ATOMIC_SEQ_CST);
    sys3(SYS_futex, (long)&g_ipc_generation, FUTEX_WAKE_PRIVATE, 0x7fffffff);
}

/* Logging helpers */
static void ipc_print_str(const char *s) {
    size_t len = 0;
    while (s[len]) len++;
    sys_write(2, s, len);
}

static void ipc_print_uint(uint64_t val) {
    char buf[32];
    int idx = 31;
    buf[idx--] = '\0';
    if (val == 0) {
        buf[idx--] = '0';
    } else {
        while (val > 0) {
            buf[idx--] = '0' + (val % 10);
            val /= 10;
        }
    }
    ipc_print_str(&buf[idx + 1]);
}

static void ipc_print_hex(uint64_t val) {
    char buf[32];
    int idx = 31;
    buf[idx--] = '\0';
    if (val == 0) {
        buf[idx--] = '0';
    } else {
        const char hex[] = "0123456789abcdef";
        while (val > 0) {
            buf[idx--] = hex[val & 0xf];
            val >>= 4;
        }
    }
    ipc_print_str(&buf[idx + 1]);
}

/* One write(2) per trace line: helpers and the UI process share stderr, and
 * piecewise writes from several processes interleave mid-line. */
struct ipc_line { unsigned n; char b[256]; };
static void ipc_line_str(struct ipc_line *l, const char *s) {
    while (*s && l->n < sizeof(l->b) - 1) l->b[l->n++] = *s++;
}
static void ipc_line_uint(struct ipc_line *l, uint64_t v) {
    char d[20];
    int k = 0;
    do { d[k++] = (char)('0' + v % 10); v /= 10; } while (v);
    while (k && l->n < sizeof(l->b) - 1) l->b[l->n++] = d[--k];
}
static void ipc_line_hex(struct ipc_line *l, uint64_t v) {
    char d[16];
    int k = 0;
    do { d[k++] = "0123456789abcdef"[v & 15]; v >>= 4; } while (v);
    while (k && l->n < sizeof(l->b) - 1) l->b[l->n++] = d[--k];
}
/* Monotonic milliseconds, comparable across the UI process and its helpers. */
static void ipc_line_time(struct ipc_line *l) {
    long sec = 0, nsec = 0;
    if (ipc_raw_clock_mono(&sec, &nsec)) return;
    ipc_line_str(l, " t_ms=");
    ipc_line_uint(l, (uint64_t)sec * 1000u + (uint64_t)nsec / 1000000u);
}
static void ipc_line_flush(struct ipc_line *l) {
    l->b[l->n++] = '\n';
    sys_write(2, l->b, l->n);
}

static uint32_t g_logged_kobject_ids[64];
static uint32_t g_logged_kobject_count = 0;

static void ipc_log_kobject_id(uint32_t id) {
    for (uint32_t i = 0; i < g_logged_kobject_count; i++) {
        if (g_logged_kobject_ids[i] == id) return;
    }
    if (g_logged_kobject_count < 64) {
        g_logged_kobject_ids[g_logged_kobject_count++] = id;
    }
    ipc_print_str("[lsk] kobject msg id ");
    ipc_print_uint(id);
    ipc_print_str("\n");
}

/* Data Model */
#define MAX_ENTRIES 2048
#define MAX_PORTS   2048
#define PORT_KOBJECT_CAS_DISPLAY 12
#define IPC_PORT_REMOTE 13 /* no receive right in this space */

/* Standalone IPC host fixtures stub BKS and do not link the display service. */
#ifndef __APPLE__
#pragma weak cas_display_enabled
#pragma weak cas_display_register_locked
#pragma weak cas_display_process_msg
#endif

static mach_port_t g_trust_service;
static void trust_bridge_free(struct trust_bridge_frame *);
struct ipc_kmsg;
static int trust_bridge_materialize(struct trust_bridge_frame *, mach_msg_header_t *);
static void trust_bridge_trailer(uint8_t *, uint32_t, const struct ipc_kmsg *);

struct ipc_kmsg {
    struct trust_bridge_frame *trust_frame;
    uint32_t trust_uid, trust_pid;
    struct ipc_kmsg *next;
    uint32_t size;           /* size of message body as sent */
    uint32_t alloc_size;     /* >0 if allocated via sys_mmap */
    uint32_t seqno;          /* sequence number */
    uint32_t owned_desc_end; /* end of copied-in descriptors owned by this message */
    uint32_t send_destination[2]; /* COPY/MAKE/MOVE_SEND destination held until dequeue */
    struct ipc_port *reply_port; /* in-flight reply port */
    uint32_t reply_gen;      /* generation of reply_port at send time (M6) */
    uint8_t reply_type;      /* in-flight reply type: SEND or SEND_ONCE */
    uint8_t is_complex;
    uint8_t is_launchd;      /* 1 if message is from launchd (PID 1, UID 0) */
    uint8_t listener_index : 2; /* declaration owning a deferred check-in */
    uint8_t is_listener_checkin : 1; /* a deferred 0x325 reply, never a generic descriptor */
    uint8_t is_cas_reply : 1; /* complex CAS replies borrow one immutable OOL plist */
    uint8_t is_kernel_notification : 1;
    uint8_t is_iokit_event_create : 1; /* scalar send right in the 23G90 reply */
    uint8_t data[];          /* payload (header + descriptors + body) */
};

#define IPC_PORT_MAX_PSETS 32

struct ipc_port {
    uint32_t in_use;
    uint32_t has_receive_right;
    struct ipc_port *receive_destination; /* enclosing message's port while MOVE_RECEIVE is in transit */
    uint32_t gen;            /* liveness epoch (M6): bumped on alloc and on receive-right destroy */
    uint32_t kobject_kind;
    uint32_t relay_watch, relay_exports; /* positive indices/counts, zero for purely local ports */
    int relay_identity_fd;
    uint64_t relay_cookie;
    mach_port_name_t svc_alias; /* SVCHOST connection port: name of the service port it belongs to */
    uint32_t listener_token[2]; /* service (slot, generation) at connection construction */
    uint32_t listener_gen; /* nonzero only on ports allocated for a named listener */
    
    struct ipc_kmsg *queue_head;
    struct ipc_kmsg *queue_tail;
    uint32_t msgcount;
    uint32_t qlimit;
    uint32_t seqno;
    uint32_t mscount;
    uint32_t srights;
    uint32_t sorights;
    struct ipc_port **iokit_owner; /* static iterator/connection slot, not a user name */
    uint32_t iokit_refs; /* one per namespace entry or queued send right */
    uint32_t iokit_callouts_reserved;
    void (*iokit_cleanup)(struct ipc_port *);
    
    uint64_t context;
    uint64_t guard;
    uint32_t guarded;
    uint32_t guard_flags;
    
    /* Port sets holding this receive right. XNU lets one port belong to
     * several sets: CFRunLoop inserts its single _wakeUpPort into the port
     * set of every mode (__CFRunLoopCopyMode), so a one-set field let the
     * newest mode steal the wakeup port and CFRunLoopWakeUp never woke a
     * loop sleeping in an older mode. */
    mach_port_name_t pset_names[IPC_PORT_MAX_PSETS];
    uint32_t pset_count;
    
    /* mk_timer */
    uint64_t timer_deadline;
    uint32_t timer_armed;
    
    /* Notifications */
    uint32_t nsrequest[2];   /* owned send-once right, identified by port and generation */

    uint32_t is_reply_port;
    uint32_t is_special_reply_port;

    /* Named memory entry (PORT_KOBJECT_MEM_ENTRY) */
    struct ipc_mem_entry mem;

    /* Mach semaphore (PORT_KOBJECT_SEMAPHORE) */
    int sem_fd;
    uint32_t sem_waiters;
    uint8_t sem_terminated;

    /* Fileport (PORT_KOBJECT_FILEPORT) */
    int fileport_fd;
};

struct ipc_entry {
    struct ipc_port *port;
    uint32_t type;         /* MACH_PORT_TYPE_* */
    uint32_t urefs;        /* send urefs */
    uint32_t dead_urefs;   /* dead-name urefs */
    uint32_t dnrequest[2]; /* dead-name notification for this name, not other aliases */
    uint16_t generation;
    uint16_t in_use;
    uint32_t pset_last_member; /* entry index of the last member dequeued */
    /* The name a thread publishes in TSD[3]. The thread itself holds one
     * uref (XNU: the thread's own self reference), so guest deallocations
     * of mach_thread_self() never recycle the name while the thread lives:
     * a recycled name aliases two threads in libdispatch/os_unfair_lock
     * owner words. */
    uint32_t thread_self_pinned;
};

static struct ipc_entry g_entries[MAX_ENTRIES];
/* Highest entry index ever made in_use (ipc_lock). Never shrinks, so
 * namespace scans can stop here instead of at MAX_ENTRIES. */
static uint32_t g_entry_peak = 3;

static inline void ipc_entry_note_used(uint32_t idx) {
    if (idx > g_entry_peak) g_entry_peak = idx;
}

/* Port-set membership (ipc_lock held). A port may be in several sets. */
static inline int ipc_port_in_pset(const struct ipc_port *p, mach_port_name_t set) {
    uint32_t n = p->pset_count;
    for (uint32_t i = 0; i < n && i < IPC_PORT_MAX_PSETS; i++)
        if (p->pset_names[i] == set) return 1;
    return 0;
}

static int ipc_port_pset_remove(struct ipc_port *p, mach_port_name_t set) {
    for (uint32_t i = 0; i < p->pset_count; i++) {
        if (p->pset_names[i] != set) continue;
        p->pset_names[i] = p->pset_names[p->pset_count - 1];
        p->pset_names[p->pset_count - 1] = 0;
        __atomic_store_n(&p->pset_count, p->pset_count - 1, __ATOMIC_RELEASE);
        return 1;
    }
    return 0;
}

static inline void ipc_port_pset_clear(struct ipc_port *p) {
    __atomic_store_n(&p->pset_count, 0, __ATOMIC_RELEASE);
}

/* Consume one send uref; a live thread keeps its own self reference. */
static inline void ipc_entry_drop_uref(struct ipc_entry *e) {
    if (e->urefs > (e->thread_self_pinned ? 1u : 0u)) e->urefs--;
}
static struct ipc_port  g_ports[MAX_PORTS];
static struct ipc_entry g_host_entry;
static struct ipc_port  g_host_port;
static void relay_release_proxy_locked(struct ipc_port *p);
static void relay_port_died_locked(struct ipc_port *p);
static void relay_queue_space_locked(struct ipc_port *p);
static int g_ipc_inited = 0;

struct launchd_listener launchd_listeners[LAUNCHD_LISTENERS];
_Static_assert(LAUNCHD_LISTENERS <= 4, "listener index must fit in a queued reply");

struct ipc_port *ipc_named_listener_lookup_locked(const struct launchd_listener *listener) {
    /* A receive-right move does not invalidate the listening port's epoch. */
    return ipc_desc_load_port((const uint8_t *)listener->port);
}

struct ipc_port *ipc_launchd_listener_lookup_locked(void) {
    return ipc_named_listener_lookup_locked(&launchd_listeners[0]);
}

/* M6: in-flight port descriptors carry (slot index, generation) instead of a
 * raw struct ipc_port *, so a port destroyed while a message is queued
 * cannot deliver a name for a dead (or reused) port. The pointer is
 * reconstructed and validated at receive. The store helper is exported
 * (ipc.h) because launchd.c builds a descriptor in its reply buffer too. */
void ipc_desc_store_port(uint8_t *desc_ptr, struct ipc_port *port) {
    if (!port) {
        *(uint32_t *)desc_ptr = 0xffffffffu;
        *(uint32_t *)(desc_ptr + 4) = 0;
        return;
    }
    *(uint32_t *)desc_ptr = (uint32_t)(port - g_ports);
    *(uint32_t *)(desc_ptr + 4) = port->gen;
}

struct ipc_port *ipc_desc_load_port(const uint8_t *desc_ptr) {
    uint32_t idx = *(const uint32_t *)desc_ptr;
    uint32_t gen = *(const uint32_t *)(desc_ptr + 4);
    if (idx >= MAX_PORTS) return NULL;
    struct ipc_port *p = &g_ports[idx];
    if (!p->in_use || p->gen != gen) return NULL;
    return p;
}

static void ipc_iokit_release_locked(struct ipc_port *p) {
    if (!p || !p->iokit_owner) return;
    if (--p->iokit_refs) return;
    if (p->iokit_cleanup) p->iokit_cleanup(p);
    *p->iokit_owner = NULL;
    p->iokit_owner = NULL;
    p->in_use = 0;
}

/* Called only for descriptors translated by IPC. A message owns its copy
 * until copyout has installed a namespace entry, or the queue drops it. */
static void ipc_iokit_hold_desc(struct ipc_kmsg *k, uint8_t *desc, struct ipc_port *p) {
    if (p && p->iokit_owner) {
        p->iokit_refs++;
        k->owned_desc_end = (uint32_t)(desc + 12 - k->data);
    }
}

static unsigned ipc_descriptor_size(uint8_t type) {
    if (type == MACH_MSG_OOL_PORTS_DESCRIPTOR) return 24;
    if (type == MACH_MSG_OOL_DESCRIPTOR || type == MACH_MSG_OOL_VOLATILE_DESCRIPTOR) return 16;
    return 12;
}

/* Static kmsg pool for small messages <= 1024 bytes */
#define KMSG_POOL_COUNT 256
#define KMSG_SLOT_SIZE  1024

static uint8_t g_kmsg_pool[KMSG_POOL_COUNT][sizeof(struct ipc_kmsg) + KMSG_SLOT_SIZE] __attribute__((aligned(16)));
static uint8_t g_kmsg_in_use[KMSG_POOL_COUNT];

static struct ipc_kmsg *kmsg_alloc(uint32_t size) {
    if (size <= KMSG_SLOT_SIZE) {
        for (int i = 0; i < KMSG_POOL_COUNT; i++) {
            if (!g_kmsg_in_use[i]) {
                g_kmsg_in_use[i] = 1;
                struct ipc_kmsg *k = (struct ipc_kmsg *)g_kmsg_pool[i];
                k->trust_frame = NULL;
                k->trust_uid = k->trust_pid = 0;
                k->next = NULL;
                k->size = size;
                k->alloc_size = 0;
                k->seqno = 0;
                k->reply_port = NULL;
                k->reply_gen = 0;
                k->owned_desc_end = 0;
                ipc_desc_store_port((uint8_t *)k->send_destination, NULL);
                k->reply_type = 0;
                k->is_complex = 0;
                k->is_launchd = 0;
                k->is_listener_checkin = 0;
                k->is_cas_reply = 0;
                k->is_kernel_notification = 0;
                k->is_iokit_event_create = 0;
                return k;
            }
        }
    }
    /* Fallback to anonymous mmap */
    size_t total = sizeof(struct ipc_kmsg) + size;
    size_t rounded = (total + 4095) & ~4095;
    void *p = sys_mmap(0, rounded, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if ((uintptr_t)p >= (uintptr_t)-4095) return NULL;
    struct ipc_kmsg *k = (struct ipc_kmsg *)p;
    k->trust_frame = NULL;
    k->trust_uid = k->trust_pid = 0;
    k->next = NULL;
    k->size = size;
    k->alloc_size = (uint32_t)rounded;
    k->seqno = 0;
    k->reply_port = NULL;
    k->reply_gen = 0;
    k->owned_desc_end = 0;
    ipc_desc_store_port((uint8_t *)k->send_destination, NULL);
    k->reply_type = 0;
    k->is_complex = 0;
    k->is_launchd = 0;
    k->is_listener_checkin = 0;
    k->is_cas_reply = 0;
    k->is_kernel_notification = 0;
    k->is_iokit_event_create = 0;
    return k;
}

static void kmsg_release_storage(struct ipc_kmsg *kmsg) {
    if (kmsg->trust_frame) trust_bridge_free(kmsg->trust_frame);
    if (kmsg->is_listener_checkin) {
        struct launchd_listener *listener = &launchd_listeners[kmsg->listener_index];
        if (listener->pending == kmsg) listener->pending = NULL;
    }
    if (kmsg->alloc_size > 0) {
        sys_munmap(kmsg, kmsg->alloc_size);
        return;
    }
    uintptr_t addr = (uintptr_t)kmsg;
    uintptr_t pool_base = (uintptr_t)g_kmsg_pool;
    uintptr_t slot_total = sizeof(struct ipc_kmsg) + KMSG_SLOT_SIZE;
    if (addr >= pool_base && addr < pool_base + KMSG_POOL_COUNT * slot_total) {
        int idx = (int)((addr - pool_base) / slot_total);
        if (idx >= 0 && idx < KMSG_POOL_COUNT) {
            g_kmsg_in_use[idx] = 0;
        }
    }
}

static inline uint32_t ipc_get_trailer_size(uint64_t option) {
    uint32_t elem = (option >> 24) & 0xf;
    switch (elem) {
        case 0: return 8;
        case 1: return 12;
        case 2: return 20;
        case 3: return 52;
        case 4: return 60;
        default: return 68;
    }
}

static void ipc_fill_trailer(uint8_t *p, uint32_t trailer_size, uint32_t seqno, struct ipc_port *port,
                             int is_launchd, int is_kernel_notification) {
    if (trailer_size < 8) return;
    uint32_t *w = (uint32_t *)p;
    w[0] = 0;             /* msgh_trailer_type = 0 */
    w[1] = trailer_size;  /* msgh_trailer_size */
    if (trailer_size >= 12) {
        w[2] = seqno;     /* msgh_seqno */
    }
    uint32_t uid = is_launchd || is_kernel_notification ? 0 : 501;
    uint32_t pid = is_kernel_notification ? 0 : is_launchd ? 1 : (uint32_t)sys0(SYS_getpid);
    if (trailer_size >= 20) {
        w[3] = uid;       /* sender security token {uid, gid} */
        w[4] = is_kernel_notification ? 1 : uid; /* KERNEL_SECURITY_TOKEN = {0,1} */
    }
    if (trailer_size >= 52) {
        /* audit token */
        w[5] = uid;
        w[6] = uid;
        w[7] = uid;
        w[8] = uid;
        w[9] = uid;
        w[10] = pid;
        w[11] = 0;
        w[12] = is_kernel_notification ? 0 : 1;
    }
    if (trailer_size >= 60) {
        uint64_t context = port ? port->context : 0;
        memcpy(p + 52, &context, sizeof(context));
    }
    if (trailer_size >= 68) {
        uint64_t filter = 0;
        memcpy(p + 60, &filter, sizeof(filter));
    }
}

/* 067 lane 09: descriptor walk bounds. The descriptor count comes
 * from the message itself, so a corrupt count used to walk desc_ptr
 * past the end of the message, reading stale pool bytes as
 * descriptors and, for port descriptors, writing a pointer there,
 * and for OOL descriptors copying and deallocating a garbage address
 * with a garbage size. Every walk below stops at the end of the
 * message it walks. */
static int ipc_desc_fits(const uint8_t *p, const uint8_t *end, uint32_t need) {
    if (!p || (uintptr_t)p > (uintptr_t)end) return 0;
    return (uintptr_t)end - (uintptr_t)p >= (uintptr_t)need;
}

/* 067 lane 09: OOL range probe. The sender's OOL descriptor carries
 * the address and size; the old code trusted both, so an inflated
 * size copied past the source mapping into neighbouring live heap
 * and then deallocated the neighbouring live pages. msync with
 * MS_ASYNC only proves the pages are mapped; it touches no content
 * and does no I/O. The probe rounds to the 4 KiB host page, not
 * the 16 KiB guest page: a mapping can start on a 4 KiB boundary,
 * and rounding down to 16 KiB would report a valid range as
 * unmapped (same idiom as lane 02's vm_copy validator). A zero
 * length range is trivially mapped. The probe cannot tell a
 * PROT_NONE page from a readable one, so a fault inside the copy
 * loop on a no-access source is still possible; that is the
 * pre-existing behaviour, not something this probe makes worse. */
static int ipc_range_mapped(uint64_t addr, uint32_t len) {
    uint64_t start, end;
    if (len == 0) return 1;
    if (addr + (uint64_t)len < addr) return 0;
    start = addr & ~4095ULL;
    end = (addr + (uint64_t)len + 4095ULL) & ~4095ULL;
    return sys3(SYS_msync, (long)start, (long)(end - start), 1 /* MS_ASYNC */) == 0;
}

/* 067 lane 09: descriptor table validation, run on the sender's
 * buffer before the message is copied or any right is consumed.
 * Send-side descriptors carry names; queued descriptors carry tokens. */
static int ipc_msg_desc_check(const mach_msg_header_t *hdr, uint32_t size, int sending) {
    const uint8_t *msg = (const uint8_t *)hdr;
    const uint8_t *end = msg + size;
    const uint8_t *p;
    uint32_t count, i;
    int bad_size = sending ? MACH_SEND_MSG_TOO_SMALL : MACH_RCV_INVALID_TYPE;
    if (!(hdr->msgh_bits & MACH_MSGH_BITS_COMPLEX)) return MACH_MSG_SUCCESS;
    if (size < sizeof(mach_msg_header_t) + sizeof(mach_msg_body_t)) return bad_size;
    count = ((const mach_msg_body_t *)(msg + sizeof(mach_msg_header_t)))->msgh_descriptor_count;
    p = msg + sizeof(mach_msg_header_t) + sizeof(mach_msg_body_t);
    for (i = 0; i < count; i++) {
        uint8_t type;
        uint32_t need;
        if (!ipc_desc_fits(p, end, 12)) return bad_size;
        type = p[11];
        need = ipc_descriptor_size(type);
        if (!ipc_desc_fits(p, end, need)) return bad_size;
        if (sending && (type == MACH_MSG_PORT_DESCRIPTOR || type == MACH_MSG_GUARDED_PORT_DESCRIPTOR)) {
            struct ipc_port *port = ipc_port_from_name(*(const mach_port_name_t *)p);
            if (port && port->iokit_owner && p[10] != MACH_MSG_TYPE_COPY_SEND && p[10] != MACH_MSG_TYPE_MOVE_SEND)
                return MACH_SEND_INVALID_RIGHT;
        }
        if (need == 16) {
            uint64_t addr;
            uint32_t sz = *(const uint32_t *)(p + 12);
            /* 067 lane 09: the OOL address is read with memcpy
             * because the wire layout puts it at offset 28, which
             * is 4-aligned, so a direct 8-byte load is unaligned
             * by construction (UBSan flags it; arm64 tolerates it).
             * The size field at offset 12 is 4-aligned, so a
             * direct 4-byte load is fine. */
            memcpy(&addr, p, sizeof addr);
            if (addr && !ipc_range_mapped(addr, sz)) return bad_size;
        }
        p += need;
    }
    return MACH_MSG_SUCCESS;
}

/* Forward declaration: defined below (port allocation section). Used by
 * the send-once notification hook (M5). */
static mach_port_name_t ipc_port_get_name_for_recv(struct ipc_port *port);

static void ipc_enqueue_locked(struct ipc_port *port, struct ipc_kmsg *msg, mach_port_name_t receiver) {
    if (port->queue_tail) port->queue_tail->next = msg;
    else port->queue_head = msg;
    port->queue_tail = msg;
    port->msgcount++;
    msg->seqno = ++port->seqno;
    ipc_enqueue_hook_deferred(receiver, msg->size);
    ipc_notify_all();
}

/* Consume a send-once right. Only this kernel-originated enqueue gets a
 * kernel trailer; an application is free to use these same message IDs. */
static void ipc_notify_port_locked(struct ipc_port *rp, mach_msg_id_t id, uint32_t value) {
    if (!rp) return;
    if (rp->sorights) rp->sorights--;
    if (rp->kobject_kind == IPC_PORT_REMOTE) {
        /* Dropping the last send-once endpoint wakes its owner's ingress.
         * The owner issues the kernel notification with its own trailer. */
        relay_release_proxy_locked(rp);
        return;
    }
    if (!rp->has_receive_right && !rp->receive_destination) return;
    uint32_t size = id == MACH_NOTIFY_SEND_ONCE ? sizeof(mach_msg_header_t) : sizeof(mach_no_senders_notification_t);
    struct ipc_kmsg *msg = kmsg_alloc(size);
    if (!msg) return;
    mach_msg_header_t *h = (mach_msg_header_t *)msg->data;
    *h = (mach_msg_header_t){ .msgh_bits = MACH_MSG_TYPE_MOVE_SEND_ONCE, .msgh_size = size, .msgh_id = id };
    if (size > sizeof(*h)) {
        /* NO_SENDERS, DEAD_NAME and PORT_DELETED carry NDR + a 32-bit value. */
        mach_no_senders_notification_t *n = (void *)h;
        n->NDR = (NDR_record_t){.int_rep = 1};
        n->not_count = value;
    }
    msg->is_kernel_notification = 1;
    ipc_enqueue_locked(rp, msg, ipc_port_get_name_for_recv(rp));
}

static void ipc_send_once_notify_port_locked(struct ipc_port *rp) {
    ipc_notify_port_locked(rp, MACH_NOTIFY_SEND_ONCE, 0);
}

static struct ipc_port *ipc_take_request(uint32_t token[2]) {
    struct ipc_port *port = ipc_desc_load_port((const uint8_t *)token);
    ipc_desc_store_port((uint8_t *)token, NULL);
    return port;
}

static void ipc_port_mem_entry_release_locked(struct ipc_port *p);
static void ipc_port_sem_release_locked(struct ipc_port *p);
static void ipc_port_fileport_release_locked(struct ipc_port *p);

static void ipc_release_send_locked(struct ipc_port *p) {
    if (p->srights && --p->srights == 0) {
        ipc_notify_port_locked(ipc_take_request(p->nsrequest), MACH_NOTIFY_NO_SENDERS, p->mscount);
        ipc_port_mem_entry_release_locked(p);
        ipc_port_sem_release_locked(p);
        ipc_port_fileport_release_locked(p);
        if (p->kobject_kind == IPC_PORT_REMOTE) relay_release_proxy_locked(p);
    }
}

/* Initialization */
void ipc_init(void) {
    if (g_ipc_inited) return;
    ipc_lock();
    if (g_ipc_inited) {
        ipc_unlock();
        return;
    }

    for (int i = 0; i < MAX_ENTRIES; i++) {
        g_entries[i].generation = 3;
        g_entries[i].in_use = 0;
    }
    for (int i = 0; i < MAX_PORTS; i++) {
        g_ports[i].in_use = 0;
    }

    /* Index 1: 0x103 = mach_task_self_ */
    g_entries[1].in_use = 1;
    g_entries[1].generation = 3;
    g_entries[1].port = &g_ports[1];
    g_entries[1].type = MACH_PORT_TYPE_SEND;
    g_entries[1].urefs = 0xffff;
    g_ports[1].in_use = 1;
    g_ports[1].kobject_kind = PORT_KOBJECT_TASK;
    g_ports[1].has_receive_right = 1;
    g_ports[1].qlimit = MACH_PORT_QLIMIT_LARGE;

    /* Index 2: 0x203 = bootstrap_port */
    g_entries[2].in_use = 1;
    g_entries[2].generation = 3;
    g_entries[2].port = &g_ports[2];
    g_entries[2].type = MACH_PORT_TYPE_SEND;
    g_entries[2].urefs = 0xffff;
    g_ports[2].in_use = 1;
    g_ports[2].kobject_kind = PORT_KOBJECT_LAUNCHD;
    g_ports[2].has_receive_right = 0;
    g_ports[2].qlimit = MACH_PORT_QLIMIT_LARGE;

    /* Index 3: 0x303 = mach_thread_self for main thread */
    g_entries[3].in_use = 1;
    g_entries[3].generation = 3;
    g_entries[3].port = &g_ports[3];
    g_entries[3].type = MACH_PORT_TYPE_SEND;
    g_entries[3].urefs = 0xffff;
    g_ports[3].in_use = 1;
    g_ports[3].kobject_kind = PORT_KOBJECT_THREAD;
    g_ports[3].has_receive_right = 1;
    g_ports[3].qlimit = MACH_PORT_QLIMIT_LARGE;

    /* Host port 0x104 */
    g_host_entry.in_use = 1;
    g_host_entry.generation = 4;
    g_host_entry.port = &g_host_port;
    g_host_entry.type = MACH_PORT_TYPE_SEND;
    g_host_entry.urefs = 0xffff;
    g_host_port.in_use = 1;
    g_host_port.kobject_kind = PORT_KOBJECT_HOST;
    g_host_port.has_receive_right = 1;
    g_host_port.qlimit = MACH_PORT_QLIMIT_LARGE;

    /* Port 4: BackBoard display service kobject */
    g_ports[4].in_use = 1;
    g_ports[4].kobject_kind = PORT_KOBJECT_BKS_DISPLAY;
    g_ports[4].has_receive_right = 1;
    g_ports[4].qlimit = MACH_PORT_QLIMIT_LARGE;
    g_ports[4].srights = 1;

    /* Port 5/6: fake com.apple.iohideventsystem service & connection kobjects */
    g_ports[5].in_use = 1;
    g_ports[5].kobject_kind = PORT_KOBJECT_HIDSYS;
    g_ports[5].has_receive_right = 1;
    g_ports[5].qlimit = MACH_PORT_QLIMIT_LARGE;
    g_ports[5].srights = 1;

    g_ports[6].in_use = 1;
    g_ports[6].kobject_kind = PORT_KOBJECT_HIDSYS;
    g_ports[6].has_receive_right = 1;
    g_ports[6].qlimit = MACH_PORT_QLIMIT_LARGE;
    g_ports[6].srights = 1;

    g_ipc_inited = 1;
    ipc_unlock();
}

struct ipc_port *ipc_get_bks_display_port(void) {
    return &g_ports[4];
}

struct ipc_port *ipc_get_hidsys_port(void) {
    if (!hidsys_is_enabled()) return NULL;
    return &g_ports[5];
}

struct ipc_port *ipc_get_hidsys_conn_port(void) {
    if (!hidsys_is_enabled()) return NULL;
    return &g_ports[6];
}

void ipc_port_retain_send(struct ipc_port *port) {
    if (port) port->srights++;
}

void ipc_set_trace(int trace) {
    g_ipc_trace = trace;
}

mach_port_t ipc_task_self(void) {
    if (!g_ipc_inited) ipc_init();
    return 0x103;
}

/* Port and Entry Allocation */
static struct ipc_port *ipc_port_new(uint32_t kobject_kind) {
    for (int i = 4; i < MAX_PORTS; i++) {
        if (!g_ports[i].in_use) {
            struct ipc_port *p = &g_ports[i];
            p->in_use = 1;
            p->gen++; /* new liveness epoch (M6) */
            p->has_receive_right = 1;
            p->receive_destination = NULL;
            p->kobject_kind = kobject_kind;
            p->relay_watch = p->relay_exports = 0;
            p->relay_identity_fd = -1;
            p->relay_cookie = 0;
            p->svc_alias = MACH_PORT_NULL;
            ipc_desc_store_port((uint8_t *)p->listener_token, NULL);
            p->queue_head = NULL;
            p->queue_tail = NULL;
            p->msgcount = 0;
            p->qlimit = MACH_PORT_QLIMIT_DEFAULT;
            p->seqno = 0;
            p->mscount = 0;
            p->srights = 0;
            p->sorights = 0;
            p->iokit_owner = NULL;
            p->iokit_refs = 0;
            p->iokit_callouts_reserved = 0;
            p->iokit_cleanup = NULL;
            p->context = 0;
            p->guard = 0;
            p->guarded = 0;
            p->guard_flags = 0;
            ipc_port_pset_clear(p);
            p->timer_deadline = 0;
            p->timer_armed = 0;
            ipc_desc_store_port((uint8_t *)p->nsrequest, NULL);
            p->is_reply_port = 0;
            p->is_special_reply_port = 0;
            p->listener_gen = 0;
            p->mem.fd = -1;
            p->sem_fd = -1;
            p->sem_waiters = 0;
            p->sem_terminated = 0;
            p->fileport_fd = -1;
            return p;
        }
    }
    return NULL;
}

static struct ipc_entry *ipc_entry_new(mach_port_name_t *out_name) {
    for (int i = 4; i < MAX_ENTRIES; i++) {
        if (!g_entries[i].in_use) {
            g_entries[i].in_use = 1;
            uint16_t gen = g_entries[i].generation;
            if ((gen & 3) != 3) gen = 3;
            g_entries[i].generation = gen;
            g_entries[i].port = NULL;
            g_entries[i].type = MACH_PORT_TYPE_NONE;
            g_entries[i].urefs = 0;
            g_entries[i].dead_urefs = 0;
            g_entries[i].thread_self_pinned = 0;
            ipc_entry_note_used((uint32_t)i);
            *out_name = (mach_port_name_t)((i << 8) | (gen & 0xff));
            return &g_entries[i];
        }
    }
    return NULL;
}

static struct ipc_entry *ipc_entry_lookup(mach_port_name_t name) {
    if (name == 0 || name == MACH_PORT_DEAD) return NULL;
    if (name == 0x104) return &g_host_entry;
    uint32_t idx = name >> 8;
    uint32_t gen = name & 0xff;
    if (idx < MAX_ENTRIES && g_entries[idx].in_use && g_entries[idx].generation == gen) {
        return &g_entries[idx];
    }
    return NULL;
}

struct ipc_port *ipc_port_from_name(mach_port_name_t name) {
    struct ipc_entry *e = ipc_entry_lookup(name);
    return e ? e->port : NULL;
}

static void ipc_entry_free(struct ipc_entry *e) {
    if (!e || e == &g_host_entry) return;
    struct ipc_port *released = e->port;
    mach_port_name_t name = ((uint32_t)(e - g_entries) << 8) | (e->generation & 0xff);
    ipc_notify_port_locked(ipc_take_request(e->dnrequest), MACH_NOTIFY_PORT_DELETED, name);
    if (released && released->kobject_kind == PORT_KOBJECT_THREAD) {
#if defined(__APPLE__)
        lsk_thread_port_invalidated(name);
#else
        /* Standalone host IPC tests do not link the guest thread implementation. */
        extern void lsk_thread_port_invalidated(uint32_t) __attribute__((weak));
        if (lsk_thread_port_invalidated) lsk_thread_port_invalidated(name);
#endif
    }
    ipc_iokit_release_locked(released);
    if (e->type & MACH_PORT_TYPE_PORT_SET) {
        /* Destroying a set removes it from its members; a later set that
         * reuses this name must not inherit them. */
        for (uint32_t i = 0; i < MAX_PORTS; i++)
            if (g_ports[i].pset_count) ipc_port_pset_remove(&g_ports[i], name);
        ipc_notify_all();
    }
    e->in_use = 0;
    e->port = NULL;
    e->type = MACH_PORT_TYPE_NONE;
    e->urefs = 0;
    e->dead_urefs = 0;
    e->thread_self_pinned = 0;
    e->generation += 4;
    if ((e->generation & 0xff) > 0xfb || (e->generation & 3) != 3) e->generation = 3;
}

static mach_port_name_t ipc_port_get_name_for_recv(struct ipc_port *port) {
    if (!port->has_receive_right) return MACH_PORT_NULL;
    for (int i = 1; i < MAX_ENTRIES; i++) {
        if (g_entries[i].in_use && g_entries[i].port == port && (g_entries[i].type & MACH_PORT_TYPE_RECEIVE)) {
            return (mach_port_name_t)((i << 8) | g_entries[i].generation);
        }
    }
    return MACH_PORT_NULL;
}

/* The unique receive right is gone. Detach the FIFO before destroying its
 * messages: their bodies can own other receive rights with queues of their own.
 * Epochs invalidate in-flight sends only on death, never on a receive move. */
static void ipc_receive_died_locked(struct ipc_port *p, struct ipc_kmsg **discard) {
    if (p->relay_exports || p->relay_cookie || p->relay_watch) relay_port_died_locked(p);
    p->has_receive_right = 0;
    p->receive_destination = NULL;
    ipc_port_pset_clear(p); /* XNU: a dead receive right leaves every set */
    p->gen++;
    if (p->queue_tail) {
        p->queue_tail->next = *discard;
        *discard = p->queue_head;
    }
    p->queue_head = p->queue_tail = NULL;
    p->msgcount = 0;
    ipc_send_once_notify_port_locked(ipc_take_request(p->nsrequest));
    if (p->kobject_kind == PORT_KOBJECT_NONE || p->kobject_kind == IPC_PORT_REMOTE) {
        for (int i = 4; i < MAX_ENTRIES; ++i) {
            struct ipc_entry *e = &g_entries[i];
            if (!e->in_use || e->port != p) continue;
            if (e->type & (MACH_PORT_TYPE_SEND | MACH_PORT_TYPE_SEND_ONCE)) {
                struct ipc_port *notify = ipc_take_request(e->dnrequest);
                e->dead_urefs = e->urefs + (notify != NULL);
                e->urefs = 0;
                e->type = MACH_PORT_TYPE_DEAD_NAME;
                e->port = NULL;
                ipc_notify_port_locked(notify, MACH_NOTIFY_DEAD_NAME, ((uint32_t)i << 8) | e->generation);
            } else ipc_entry_free(e);
        }
        p->srights = p->sorights = 0;
        p->in_use = 0;
    }
    ipc_notify_all();
}

static void ipc_discard_right_locked(struct ipc_port *p, uint8_t disp, struct ipc_kmsg **discard) {
    if (!p) return; /* the original port died; never touch a reused slot */
    if (disp == MACH_MSG_TYPE_MOVE_RECEIVE) {
        if (p->receive_destination) ipc_receive_died_locked(p, discard);
    } else if (disp == MACH_MSG_TYPE_MOVE_SEND_ONCE || disp == MACH_MSG_TYPE_MAKE_SEND_ONCE) {
        ipc_send_once_notify_port_locked(p);
    } else {
        ipc_release_send_locked(p);
        ipc_iokit_release_locked(p);
    }
}

/* Copied-out rights and memory are disarmed in the message. Anything left
 * belongs to the queue, including a send-once reply to an abandoned request. */
static void kmsg_discard_list(struct ipc_kmsg *next) {
    while (next) {
        struct ipc_kmsg *k = next;
        next = k->next;
        if (k->is_iokit_event_create) {
            struct ipc_port *event = ipc_desc_load_port(k->data + 44);
            if (event) ipc_discard_right_locked(event, MACH_MSG_TYPE_MOVE_SEND, &next);
        }
        struct ipc_port *dest = ipc_desc_load_port((const uint8_t *)k->send_destination);
        if (dest) ipc_release_send_locked(dest);
        if (k->reply_port && k->reply_port->in_use && k->reply_port->gen == k->reply_gen)
            ipc_discard_right_locked(k->reply_port, k->reply_type, &next);
        for (uint32_t off = sizeof(mach_msg_base_t); off < k->owned_desc_end;) {
            uint8_t *desc = k->data + off;
            uint8_t type = desc[11];
            if (type == MACH_MSG_PORT_DESCRIPTOR || type == MACH_MSG_GUARDED_PORT_DESCRIPTOR) {
                ipc_discard_right_locked(ipc_desc_load_port(desc), desc[10], &next);
            } else if (type == MACH_MSG_OOL_DESCRIPTOR || type == MACH_MSG_OOL_VOLATILE_DESCRIPTOR) {
                uint64_t address;
                memcpy(&address, desc, sizeof(address));
                if (address) mach_vm_deallocate(0x103, address, *(uint32_t *)(desc + 12));
            }
            off += ipc_descriptor_size(type);
        }
        kmsg_release_storage(k);
    }
}

static void kmsg_free(struct ipc_kmsg *k) {
    k->next = NULL;
    kmsg_discard_list(k);
}

static void ipc_drop_receive_locked(struct ipc_port *p) {
    struct ipc_kmsg *discard = NULL;
    ipc_receive_died_locked(p, &discard);
    kmsg_discard_list(discard);
}

static void ipc_move_receive_locked(struct ipc_entry *e, struct ipc_port *destination) {
    struct ipc_port *p = e->port;
    e->type &= ~MACH_PORT_TYPE_RECEIVE;
    p->has_receive_right = 0;
    p->receive_destination = destination;
    ipc_port_pset_clear(p);
    p->mscount = 0;
    p->context = p->guard = 0;
    p->guarded = p->guard_flags = 0;
    if (e->type == MACH_PORT_TYPE_NONE) ipc_entry_free(e);
}

static mach_port_name_t ipc_right_copyout(struct ipc_port *port, uint8_t right_type) {
    if (!port) return MACH_PORT_NULL;
    /* Send rights can coalesce with send/receive names, never with a send-once name. */
    if (right_type == MACH_MSG_TYPE_PORT_SEND) {
        for (int i = 1; i < MAX_ENTRIES; i++) {
            struct ipc_entry *e = &g_entries[i];
            if (e->in_use && e->port == port && (e->type & (MACH_PORT_TYPE_SEND | MACH_PORT_TYPE_RECEIVE))) {
                e->type |= MACH_PORT_TYPE_SEND;
                e->urefs++;
                return (mach_port_name_t)((i << 8) | e->generation);
            }
        }
    }
    /* Allocate new entry */
    mach_port_name_t name = 0;
    struct ipc_entry *e = ipc_entry_new(&name);
    if (!e) return MACH_PORT_NULL;
    e->port = port;
    if (port->iokit_owner) port->iokit_refs++;
    if (right_type == MACH_MSG_TYPE_PORT_SEND) {
        e->type = MACH_PORT_TYPE_SEND;
        e->urefs = 1;
    } else if (right_type == MACH_MSG_TYPE_PORT_SEND_ONCE) {
        e->type = MACH_PORT_TYPE_SEND_ONCE;
        e->urefs = 1;
    } else if (right_type == MACH_MSG_TYPE_PORT_RECEIVE) {
        e->type = MACH_PORT_TYPE_RECEIVE;
        e->urefs = 0;
    }
    return name;
}

/* No Mach name or port is consumed until the 0x325 reply is delivered. */
mach_port_name_t ipc_launchd_copyout_listener_locked(struct launchd_listener *listener) {
    struct ipc_port *port = ipc_port_new(PORT_KOBJECT_NONE);
    if (!port) return MACH_PORT_NULL;
    mach_port_name_t name = ipc_right_copyout(port, MACH_MSG_TYPE_PORT_RECEIVE);
    if (name == MACH_PORT_NULL) {
        port->in_use = 0;
        return MACH_PORT_NULL;
    }
    ipc_desc_store_port((uint8_t *)listener->port, port);
    port->listener_gen = port->gen;
    return name;
}

mach_port_t ipc_port_allocate_thread(void) {
    if (!g_ipc_inited) ipc_init();
    ipc_lock();
    struct ipc_port *port = ipc_port_new(PORT_KOBJECT_THREAD);
    if (!port) {
        ipc_unlock_raw();
        return 0x303;
    }
    mach_port_name_t name = 0;
    struct ipc_entry *e = ipc_entry_new(&name);
    if (!e) {
        port->in_use = 0;
        ipc_unlock_raw();
        return 0x303;
    }
    e->port = port;
    e->type = MACH_PORT_TYPE_SEND;
    e->urefs = 1;
    e->thread_self_pinned = 1;
    port->srights = 1;
    ipc_unlock_raw(); /* may hold wq_lock; this transaction enqueued no hook */
    return name;
}

/* Only the creator calls this, when no thread was published. Reclaim both
 * slots; a guest mach_port_destroy only releases a name. Don't drain hooks
 * while wq_spawn_worker may hold wq_lock. Never consume the 0x303 fallback. */
void ipc_thread_port_rollback(uint32_t name) {
    if ((name >> 8) < 4) return;
    ipc_lock();
    struct ipc_entry *e = ipc_entry_lookup(name);
    struct ipc_port *p = e ? e->port : NULL;
    if (p && p->in_use && p->kobject_kind == PORT_KOBJECT_THREAD &&
        e->type == MACH_PORT_TYPE_SEND && e->urefs == 1 && p->srights == 1 &&
        !p->sorights && !p->queue_head) {
        e->thread_self_pinned = 0;
        ipc_entry_free(e);
        p->srights = 0;
        p->has_receive_right = 0;
        p->in_use = 0;
    }
    ipc_unlock_raw();
}

int iokit_process_msg(const mach_msg_header_t *hdr, uint32_t send_size, uint8_t *rep_buf, uint32_t rep_cap, uint32_t *rep_size);

mach_port_name_t ipc_svchost_port_create(void) {
    if (!g_ipc_inited) ipc_init();
    ipc_lock();
    struct ipc_port *port = ipc_port_new(PORT_KOBJECT_SVCHOST);
    if (!port) {
        ipc_unlock();
        return MACH_PORT_NULL;
    }
    mach_port_name_t name = 0;
    struct ipc_entry *e = ipc_entry_new(&name);
    if (!e) {
        port->in_use = 0;
        ipc_unlock();
        return MACH_PORT_NULL;
    }
    e->port = port;
    e->type = MACH_PORT_TYPE_RECEIVE | MACH_PORT_TYPE_SEND;
    e->urefs = 1;
    port->srights = 1;
    ipc_unlock();
    return name;
}

mach_port_name_t ipc_iokit_port_create(void) {
    if (!g_ipc_inited) ipc_init();
    ipc_lock();
    mach_port_name_t name = ipc_iokit_port_create_locked(NULL);
    ipc_unlock();
    return name;
}

mach_port_name_t ipc_iokit_port_create_locked(struct ipc_port **owner) {
    struct ipc_port *port = ipc_port_new(PORT_KOBJECT_IOKIT);
    if (!port) return MACH_PORT_NULL;
    mach_port_name_t name = 0;
    struct ipc_entry *e = ipc_entry_new(&name);
    if (!e) {
        port->in_use = 0;
        return MACH_PORT_NULL;
    }
    e->port = port;
    e->type = owner ? MACH_PORT_TYPE_SEND : MACH_PORT_TYPE_RECEIVE | MACH_PORT_TYPE_SEND;
    e->urefs = 1;
    port->srights = 1;
    if (owner) {
        *owner = port;
        port->iokit_owner = owner;
        port->iokit_refs = 1;
    }
    return name;
}

void ipc_iokit_drop_client_send_locked(mach_port_name_t name) {
    struct ipc_entry *e = ipc_entry_lookup(name);
    if (e && e->port && e->port->iokit_owner && e->urefs && --e->urefs == 0) {
        ipc_entry_free(e); /* client entries carry send rights only */
    }
}

/* A relay import starts in a queued kmsg, before namespace copyout. */
struct ipc_port *ipc_iokit_import_object_locked(struct ipc_port **owner) {
    struct ipc_port *p = ipc_port_new(PORT_KOBJECT_IOKIT);
    if (p) {
        *owner = p;
        p->iokit_owner = owner;
        p->srights = p->iokit_refs = 1;
    }
    return p;
}

void ipc_iokit_retain_object_locked(struct ipc_port *p) {
    p->srights++;
    if (p->iokit_owner) p->iokit_refs++;
}

/* The current IOKit MIG transaction never releases ipc_lock. Reserve its
 * reply before acquiring a right/registering; direct parser fixtures receive
 * the reply and scalar name immediately instead of passing through a queue. */
struct ipc_event_reply { struct ipc_kmsg *message; mach_port_name_t event; };
static struct ipc_event_reply *g_event_reply;

int ipc_iokit_reserve_event_reply_locked(uint32_t size) {
    if (!g_event_reply) return KERN_SUCCESS;
    g_event_reply->message = kmsg_alloc(size);
    return g_event_reply->message ? KERN_SUCCESS : KERN_RESOURCE_SHORTAGE;
}

void ipc_iokit_return_event_locked(mach_port_name_t name) {
    if (g_event_reply) g_event_reply->event = name;
}

void ipc_iokit_on_last_right_locked(struct ipc_port *object, void (*cleanup)(struct ipc_port *)) {
    if (object && object->iokit_owner) object->iokit_cleanup = cleanup;
}

int ipc_iokit_make_wake_locked(mach_port_name_t receive, struct ipc_iokit_wake *wake) {
    struct ipc_entry *e = ipc_entry_lookup(receive);
    if (!e || !(e->type & MACH_PORT_TYPE_RECEIVE) || !e->port ||
        e->port->kobject_kind != PORT_KOBJECT_NONE) return KERN_INVALID_RIGHT;
    if (e->port->srights == UINT32_MAX) return KERN_RESOURCE_SHORTAGE;
    ++e->port->mscount;
    ipc_port_retain_send(e->port);
    ipc_desc_store_port((uint8_t *)wake->token, e->port);
    return KERN_SUCCESS;
}

int ipc_iokit_wake_live_locked(const struct ipc_iokit_wake *wake) {
    return ipc_desc_load_port((const uint8_t *)wake->token) != NULL;
}

struct ipc_port *ipc_iokit_send_object_locked(mach_port_name_t name) {
    struct ipc_entry *e = ipc_entry_lookup(name);
    return e && (e->type & MACH_PORT_TYPE_SEND) && e->urefs ? e->port : NULL;
}

void ipc_iokit_drop_wake_locked(struct ipc_iokit_wake *wake) {
    struct ipc_port *p = ipc_take_request(wake->token);
    if (p) ipc_release_send_locked(p);
}

int ipc_iokit_prepare_callout_locked(const struct ipc_iokit_wake *wake,
                                     const struct ipc_iokit_callout *args, struct ipc_kmsg **out) {
    struct ipc_port *p = ipc_desc_load_port((const uint8_t *)wake->token);
    if (!p) return KERN_INVALID_RIGHT;
    if (p->srights == UINT32_MAX || p->msgcount >= p->qlimit ||
        p->iokit_callouts_reserved >= p->qlimit - p->msgcount) return KERN_RESOURCE_SHORTAGE;

    /* 23G90 LP64 OSNotificationHeader + async completion. The kernel emits
     * four arguments; IOKit calls the framework with their address. The
     * function pointer and cookies are opaque bytes belonging to this task. */
    struct __attribute__((packed, aligned(4))) notification {
        mach_msg_header_t header;
        uint32_t content_size, type;
        uint64_t references[8];
        uint32_t result;
        uint64_t arguments[4];
        uint32_t padding;
    };
    _Static_assert(offsetof(struct notification, arguments) == 100, "IOKit LP64 completion");
    _Static_assert(sizeof(struct notification) == 136, "IOKit LP64 Mach message");
    struct ipc_kmsg *msg = kmsg_alloc(sizeof(struct notification));
    if (!msg) return KERN_RESOURCE_SHORTAGE;
    struct notification body = {
        .header = { .msgh_bits = MACH_MSG_TYPE_COPY_SEND, .msgh_size = sizeof(body), .msgh_id = 53 },
        .content_size = sizeof(body.result) + sizeof(body.arguments), .type = 150,
        .references = {0, args->callback, args->refcon},
        .arguments = {args->block, args->event, args->value, args->value >> 32},
    };
    memcpy(msg->data, &body, sizeof(body));
    msg->is_kernel_notification = 1;
    ipc_port_retain_send(p);
    ipc_desc_store_port((uint8_t *)msg->send_destination, p);
    ++p->iokit_callouts_reserved;
    *out = msg;
    return KERN_SUCCESS;
}

void ipc_iokit_finish_callout_locked(const struct ipc_iokit_wake *wake, struct ipc_kmsg *msg, int deliver) {
    struct ipc_port *p = ipc_desc_load_port((const uint8_t *)wake->token);
    if (p) --p->iokit_callouts_reserved;
    if (p && deliver) ipc_enqueue_locked(p, msg, ipc_port_get_name_for_recv(p));
    else kmsg_free(msg);
}


mach_port_name_t ipc_notifyd_port_create(void) {
    if (!g_ipc_inited) ipc_init();
    ipc_lock();
    struct ipc_port *port = ipc_port_new(PORT_KOBJECT_NOTIFYD);
    if (!port) {
        ipc_unlock();
        return MACH_PORT_NULL;
    }
    port->qlimit = NOTIFYD_SERVER_QLIMIT;
    mach_port_name_t name = 0;
    struct ipc_entry *e = ipc_entry_new(&name);
    if (!e) {
        port->in_use = 0;
        ipc_unlock();
        return MACH_PORT_NULL;
    }
    e->port = port;
    e->type = MACH_PORT_TYPE_RECEIVE | MACH_PORT_TYPE_SEND;
    e->urefs = 1;
    port->srights = 1;
    ipc_unlock();
    return name;
}

mach_port_name_t ipc_notifyd_gen_port_locked(uint32_t qlimit,
                                            mach_port_name_t *send_name_out) {
    struct ipc_port *port = ipc_port_new(PORT_KOBJECT_NONE);
    mach_port_name_t recv_name = 0;
    mach_port_name_t send_name = 0;
    struct ipc_entry *re;
    struct ipc_entry *se;
    if (!port) return MACH_PORT_NULL;
    port->qlimit = qlimit;
    re = ipc_entry_new(&recv_name);
    if (!re) {
        port->in_use = 0;
        return MACH_PORT_NULL;
    }
    se = ipc_entry_new(&send_name);
    if (!se) {
        ipc_entry_free(re);
        port->in_use = 0;
        return MACH_PORT_NULL;
    }
    re->port = port;
    re->type = MACH_PORT_TYPE_RECEIVE;
    re->urefs = 0;
    se->port = port;
    se->type = MACH_PORT_TYPE_SEND;
    se->urefs = 1;
    port->srights = 1;
    if (send_name_out) *send_name_out = send_name;
    return recv_name;
}

int ipc_notifyd_deliver_locked(mach_port_name_t dest, uint32_t msgh_id) {
    struct ipc_entry *e = ipc_entry_lookup(dest);
    struct ipc_port *p;
    struct ipc_kmsg *kmsg;
    mach_msg_header_t *h;
    if (!e || !e->port) return 0;
    p = e->port;
    if (!p->has_receive_right && !p->receive_destination) return 0;
    kmsg = kmsg_alloc(sizeof(mach_msg_header_t));
    if (!kmsg) return 0;
    h = (mach_msg_header_t *)kmsg->data;
    h->msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_PORT_SEND, 0);
    h->msgh_size = sizeof(mach_msg_header_t);
    h->msgh_remote_port = dest;
    h->msgh_local_port = MACH_PORT_NULL;
    h->msgh_voucher_port = MACH_PORT_NULL;
    h->msgh_id = msgh_id;
    /* libnotify's notify_register_dispatch watches its common port with a
     * MACH_RECV dispatch source: the knote must see the post too. */
    ipc_enqueue_locked(p, kmsg, ipc_port_get_name_for_recv(p));
    return 1;
}

mach_port_t ipc_mach_reply_port(void) {
    mach_port_name_t port = 0;
    if (!g_ipc_inited) ipc_init();
    ipc_lock();
    struct ipc_entry *e = ipc_entry_new(&port);
    if (!e) {
        ipc_unlock();
        return MACH_PORT_NULL;
    }
    struct ipc_port *p = ipc_port_new(PORT_KOBJECT_NONE);
    if (!p) {
        ipc_entry_free(e);
        ipc_unlock();
        return MACH_PORT_NULL;
    }
    p->is_reply_port = 1;
    p->is_special_reply_port = 0;
    e->port = p;
    e->type = MACH_PORT_TYPE_RECEIVE;
    ipc_unlock();
    return port;
}

mach_port_t ipc_mach_special_reply_port(void) {
    mach_port_name_t port = 0;
    if (!g_ipc_inited) ipc_init();
    ipc_lock();
    struct ipc_entry *e = ipc_entry_new(&port);
    if (!e) {
        ipc_unlock();
        return MACH_PORT_NULL;
    }
    struct ipc_port *p = ipc_port_new(PORT_KOBJECT_NONE);
    if (!p) {
        ipc_entry_free(e);
        ipc_unlock();
        return MACH_PORT_NULL;
    }
    p->is_reply_port = 0;
    p->is_special_reply_port = 1;
    e->port = p;
    e->type = MACH_PORT_TYPE_RECEIVE;
    ipc_unlock();
    return port;
}

/* Port Operations */
int ipc_port_allocate(mach_port_t task, int right, mach_port_name_t *name) {
    (void)task;
    if (!name) return KERN_INVALID_ARGUMENT;
    if (!g_ipc_inited) ipc_init();
    ipc_lock();

    mach_port_name_t new_name = 0;
    struct ipc_entry *e = ipc_entry_new(&new_name);
    if (!e) {
        ipc_unlock();
        return KERN_RESOURCE_SHORTAGE;
    }

    if (right == MACH_PORT_RIGHT_RECEIVE) {
        struct ipc_port *p = ipc_port_new(PORT_KOBJECT_NONE);
        if (!p) {
            ipc_entry_free(e);
            ipc_unlock();
            return KERN_RESOURCE_SHORTAGE;
        }
        e->port = p;
        e->type = MACH_PORT_TYPE_RECEIVE;
    } else if (right == MACH_PORT_RIGHT_PORT_SET) {
        e->port = NULL;
        e->type = MACH_PORT_TYPE_PORT_SET;
        e->pset_last_member = 0;
    } else if (right == MACH_PORT_RIGHT_DEAD_NAME) {
        e->port = NULL;
        e->type = MACH_PORT_TYPE_DEAD_NAME;
        e->dead_urefs = 1;
    } else {
        ipc_entry_free(e);
        ipc_unlock();
        return KERN_INVALID_ARGUMENT;
    }

    *name = new_name;
    if (g_ipc_trace) {
        ipc_print_str("[ipc] allocate right=");
        ipc_print_uint((uint32_t)right);
        ipc_print_str(" port=0x");
        ipc_print_hex(new_name);
        ipc_print_str("\n");
    }
    ipc_unlock();
    return KERN_SUCCESS;
}

int ipc_port_allocate_name(mach_port_t task, int right, mach_port_name_t name) {
    (void)task;
    if (name == 0 || name == MACH_PORT_DEAD) return KERN_INVALID_NAME;
    if (!g_ipc_inited) ipc_init();
    ipc_lock();

    struct ipc_entry *existing = ipc_entry_lookup(name);
    if (existing) {
        ipc_unlock();
        return KERN_NAME_EXISTS;
    }

    uint32_t idx = name >> 8;
    uint32_t gen = name & 0xff;
    if (idx >= MAX_ENTRIES || g_entries[idx].in_use) {
        ipc_unlock();
        return KERN_RESOURCE_SHORTAGE;
    }

    struct ipc_entry *e = &g_entries[idx];
    e->in_use = 1;
    e->generation = gen;
    ipc_entry_note_used(idx);

    if (right == MACH_PORT_RIGHT_RECEIVE) {
        struct ipc_port *p = ipc_port_new(PORT_KOBJECT_NONE);
        if (!p) {
            e->in_use = 0;
            ipc_unlock();
            return KERN_RESOURCE_SHORTAGE;
        }
        e->port = p;
        e->type = MACH_PORT_TYPE_RECEIVE;
    } else if (right == MACH_PORT_RIGHT_PORT_SET) {
        e->port = NULL;
        e->type = MACH_PORT_TYPE_PORT_SET;
        e->pset_last_member = 0;
    } else if (right == MACH_PORT_RIGHT_DEAD_NAME) {
        e->port = NULL;
        e->type = MACH_PORT_TYPE_DEAD_NAME;
        e->dead_urefs = 1;
    } else {
        e->in_use = 0;
        ipc_unlock();
        return KERN_INVALID_ARGUMENT;
    }

    ipc_unlock();
    return KERN_SUCCESS;
}

int ipc_port_allocate_full(mach_port_t task, int right, mach_port_t proto, void *qos, mach_port_name_t *name) {
    (void)proto; (void)qos;
    return ipc_port_allocate(task, right, name);
}

int ipc_port_construct(mach_port_t task, mach_port_options_t *options, uint64_t context, mach_port_name_t *name) {
    (void)task;
    if (!name) return KERN_INVALID_ARGUMENT;
    if (!g_ipc_inited) ipc_init();
    ipc_lock();

    mach_port_name_t new_name = 0;
    struct ipc_entry *e = ipc_entry_new(&new_name);
    if (!e) {
        ipc_unlock();
        return KERN_RESOURCE_SHORTAGE;
    }
    struct ipc_port *p = ipc_port_new(PORT_KOBJECT_NONE);
    if (!p) {
        ipc_entry_free(e);
        ipc_unlock();
        return KERN_RESOURCE_SHORTAGE;
    }

    e->port = p;
    e->type = MACH_PORT_TYPE_RECEIVE;
    p->context = context;

    if (options) {
        if (options->flags & MPO_CONNECTION_PORT) {
            struct ipc_entry *service = ipc_entry_lookup(options->service_port_name);
            if (service && (service->type & MACH_PORT_TYPE_SEND) &&
                service->port && service->port->listener_gen &&
                service->port->listener_gen == service->port->gen)
                ipc_desc_store_port((uint8_t *)p->listener_token, service->port);
        }
        if (options->flags & MPO_QLIMIT) {
            p->qlimit = options->mpl.mpl_qlimit;
        }
        if (options->flags & MPO_CONTEXT_AS_GUARD) {
            p->guard = context;
            p->guarded = 1;
        }
        if (options->flags & MPO_INSERT_SEND_RIGHT) {
            e->type |= MACH_PORT_TYPE_SEND;
            e->urefs = 1;
            p->srights = 1;
            p->mscount = 1;
        }
        if (options->flags & MPO_REPLY_PORT) {
            p->is_reply_port = 1;
        }
    }

    *name = new_name;
    if (g_ipc_trace) {
        ipc_print_str("[ipc] construct port=0x");
        ipc_print_hex(new_name);
        ipc_print_str(" flags=0x");
        ipc_print_hex(options ? options->flags : 0);
        ipc_print_str("\n");
    }
    ipc_unlock();
    return KERN_SUCCESS;
}

int ipc_port_is_connection_for_service(mach_port_t task, mach_port_name_t connection,
                                       mach_port_name_t service, uint64_t *filter_policy) {
    if (task != ipc_task_self() || !filter_policy) return KERN_INVALID_ARGUMENT;
    ipc_lock();
    struct ipc_entry *ce = ipc_entry_lookup(connection);
    struct ipc_entry *se = ipc_entry_lookup(service);
    int match = ce && (ce->type & MACH_PORT_TYPE_RECEIVE) && ce->port && ce->port->has_receive_right &&
                se && (se->type & MACH_PORT_TYPE_RECEIVE) && se->port && se->port->has_receive_right &&
                ipc_desc_load_port((const uint8_t *)ce->port->listener_token) == se->port;
    if (match) *filter_policy = 0; /* no sandbox message filter on declared services */
    if (g_ipc_trace) {
        ipc_print_str("[ipc] is_connection_for_service connection=0x"); ipc_print_hex(connection);
        ipc_print_str(" service=0x"); ipc_print_hex(service);
        ipc_print_str(match ? " -> match\n" : " -> no match\n");
    }
    ipc_unlock();
    return match ? KERN_SUCCESS : KERN_FAILURE;
}

int ipc_port_destruct(mach_port_t task, mach_port_name_t name, int delta, uint64_t guard) {
    (void)task;
    if (!g_ipc_inited) ipc_init();
    ipc_lock();

    struct ipc_entry *e = ipc_entry_lookup(name);
    if (!e || !(e->type & MACH_PORT_TYPE_RECEIVE)) {
        ipc_unlock();
        return KERN_INVALID_NAME;
    }
    struct ipc_port *p = e->port;
    if (p && p->guarded && p->guard != guard) {
        ipc_unlock();
        return KERN_INVALID_ARGUMENT;
    }

    if (delta > 0 || (int64_t)e->urefs + delta < 0) {
        ipc_unlock();
        return KERN_INVALID_VALUE;
    }
    e->urefs += delta;
    if (!e->urefs) e->type &= ~MACH_PORT_TYPE_SEND;
    e->type &= ~MACH_PORT_TYPE_RECEIVE;
    if (!e->type) ipc_entry_free(e);
    ipc_drop_receive_locked(p);
    ipc_unlock();
    return KERN_SUCCESS;
}

static void ipc_port_mem_entry_release_locked(struct ipc_port *p) {
    if (!p || p->kobject_kind != PORT_KOBJECT_MEM_ENTRY) return;
    if (p->srights > 0 || p->sorights > 0) return;
    if (p->mem.fd >= 0) {
        sys1(SYS_close, p->mem.fd);
        p->mem.fd = -1;
    }
    p->in_use = 0;
    p->gen++;
}

static void ipc_port_sem_release_locked(struct ipc_port *p) {
    if (!p || p->kobject_kind != PORT_KOBJECT_SEMAPHORE) return;
    if (p->srights > 0 || p->sorights > 0) return;
    if (p->sem_fd >= 0) {
        sys1(SYS_close, p->sem_fd);
        p->sem_fd = -1;
    }
    p->sem_waiters = 0;
    p->sem_terminated = 0;
    p->in_use = 0;
    p->gen++;
}

static void ipc_port_fileport_release_locked(struct ipc_port *p) {
    if (!p || p->kobject_kind != PORT_KOBJECT_FILEPORT) return;
    if (p->srights > 0 || p->sorights > 0) return;
    if (p->fileport_fd >= 0) {
        sys1(SYS_close, p->fileport_fd);
        p->fileport_fd = -1;
    }
    p->in_use = 0;
    p->gen++;
}

int ipc_port_deallocate(mach_port_t task, mach_port_name_t name) {
    (void)task;
    if (!g_ipc_inited) ipc_init();
    ipc_lock();

    struct ipc_entry *e = ipc_entry_lookup(name);
    if (!e) {
        ipc_unlock();
        return KERN_INVALID_NAME;
    }

    if (e->type & MACH_PORT_TYPE_DEAD_NAME) {
        if (e->dead_urefs > 0) e->dead_urefs--;
        if (e->dead_urefs == 0) {
            e->type &= ~MACH_PORT_TYPE_DEAD_NAME;
            if (e->type == MACH_PORT_TYPE_NONE) ipc_entry_free(e);
        }
        ipc_unlock();
        return KERN_SUCCESS;
    }

    if (e->type & MACH_PORT_TYPE_SEND_ONCE) {
        e->type &= ~MACH_PORT_TYPE_SEND_ONCE;
        ipc_send_once_notify_port_locked(e->port);
        if (e->type == MACH_PORT_TYPE_NONE) ipc_entry_free(e);
        ipc_unlock();
        return KERN_SUCCESS;
    }

    if (e->type & MACH_PORT_TYPE_SEND) {
        ipc_entry_drop_uref(e);
        if (e->urefs == 0) {
            e->type &= ~MACH_PORT_TYPE_SEND;
            struct ipc_port *p = e->port;
            if (p) ipc_release_send_locked(p);
            if (e->type == MACH_PORT_TYPE_NONE) ipc_entry_free(e);
        }
        ipc_unlock();
        return KERN_SUCCESS;
    }

    ipc_unlock();
    return KERN_INVALID_RIGHT;
}

int ipc_port_destroy(mach_port_t task, mach_port_name_t name) {
    (void)task;
    if (!g_ipc_inited) ipc_init();
    ipc_lock();

    struct ipc_entry *e = ipc_entry_lookup(name);
    if (!e) {
        ipc_unlock();
        return KERN_INVALID_NAME;
    }
    struct ipc_port *p = e->port;
    uint32_t rights = e->type;
    if (e->thread_self_pinned) {
        /* Drop the guest's extra urefs; the thread's own reference stays. */
        e->urefs = 1;
        ipc_unlock();
        return KERN_SUCCESS;
    }
    if (p && !(rights & MACH_PORT_TYPE_RECEIVE)) {
        if (rights & MACH_PORT_TYPE_SEND_ONCE) ipc_send_once_notify_port_locked(p);
        else if (rights & MACH_PORT_TYPE_SEND) ipc_release_send_locked(p);
    }
    ipc_entry_free(e);
    if (p && (rights & MACH_PORT_TYPE_RECEIVE)) ipc_drop_receive_locked(p);
    ipc_notify_all();
    ipc_unlock();
    return KERN_SUCCESS;
}

int ipc_port_mod_refs(mach_port_t task, mach_port_name_t name, int right, int delta) {
    (void)task;
    if (!g_ipc_inited) ipc_init();
    ipc_lock();

    struct ipc_entry *e = ipc_entry_lookup(name);
    if (!e) {
        ipc_unlock();
        return KERN_INVALID_NAME;
    }

    if (right == MACH_PORT_RIGHT_SEND) {
        if (!(e->type & MACH_PORT_TYPE_SEND)) {
            ipc_unlock();
            return KERN_INVALID_RIGHT;
        }
        int new_refs = (int)e->urefs + delta;
        if (new_refs < 0) {
            ipc_unlock();
            return KERN_INVALID_VALUE;
        }
        if (e->thread_self_pinned && new_refs == 0) new_refs = 1;
        e->urefs = (uint32_t)new_refs;
        if (e->urefs == 0) {
            e->type &= ~MACH_PORT_TYPE_SEND;
            if (e->port) ipc_release_send_locked(e->port);
            if (e->type == MACH_PORT_TYPE_NONE) ipc_entry_free(e);
        }
        ipc_unlock();
        return KERN_SUCCESS;
    }

    if (right == MACH_PORT_RIGHT_RECEIVE) {
        if (!(e->type & MACH_PORT_TYPE_RECEIVE)) {
            ipc_unlock();
            return KERN_INVALID_RIGHT;
        }
        if (delta == -1) {
            struct ipc_port *p = e->port;
            e->type &= ~MACH_PORT_TYPE_RECEIVE;
            if (e->type == MACH_PORT_TYPE_NONE) ipc_entry_free(e);
            ipc_drop_receive_locked(p);
            ipc_unlock();
            return KERN_SUCCESS;
        }
        ipc_unlock();
        return KERN_INVALID_VALUE;
    }

    if (right == MACH_PORT_RIGHT_PORT_SET) {
        if (!(e->type & MACH_PORT_TYPE_PORT_SET)) {
            /* CF logs "error 17 while trying to free port set" for this.
             * Say what the name denotes now, so a live run shows whether
             * the set entry was retyped in place or the name reused. */
            static uint32_t s_logged;
            if (delta == -1 && __atomic_fetch_add(&s_logged, 1, __ATOMIC_RELAXED) < 16) {
                ipc_print_str("[ipc] port-set free on non-set name=0x"); ipc_print_hex(name);
                ipc_print_str(" type=0x"); ipc_print_hex(e->type);
                ipc_print_str(" urefs="); ipc_print_uint(e->urefs);
                ipc_print_str(" dead_urefs="); ipc_print_uint(e->dead_urefs);
                ipc_print_str(" kobj="); ipc_print_uint(e->port ? e->port->kobject_kind : 0xff);
                ipc_print_str("\n");
            }
            ipc_unlock();
            return KERN_INVALID_RIGHT;
        }
        if (delta == 0) {
            ipc_unlock();
            return KERN_SUCCESS;
        }
        if (delta == -1) {
            for (uint32_t i = 0; i < MAX_PORTS; i++) {
                if (g_ports[i].in_use) ipc_port_pset_remove(&g_ports[i], name);
            }
            e->type &= ~MACH_PORT_TYPE_PORT_SET;
            if (e->type == MACH_PORT_TYPE_NONE) ipc_entry_free(e);
            ipc_notify_all();
            ipc_unlock();
            return KERN_SUCCESS;
        }
        ipc_unlock();
        return KERN_INVALID_VALUE;
    }

    if (right == MACH_PORT_RIGHT_DEAD_NAME) {
        int new_refs = (int)e->dead_urefs + delta;
        if (new_refs < 0) {
            ipc_unlock();
            return KERN_INVALID_VALUE;
        }
        e->dead_urefs = (uint32_t)new_refs;
        if (e->dead_urefs == 0) {
            e->type &= ~MACH_PORT_TYPE_DEAD_NAME;
            if (e->type == MACH_PORT_TYPE_NONE) ipc_entry_free(e);
        }
        ipc_unlock();
        return KERN_SUCCESS;
    }

    ipc_unlock();
    return KERN_INVALID_RIGHT;
}

int ipc_port_insert_right(mach_port_t task, mach_port_name_t name, mach_port_t poly, int polyPoly) {
    (void)task;
    if (!g_ipc_inited) ipc_init();
    ipc_lock();

    struct ipc_entry *poly_e = ipc_entry_lookup(poly);
    if (!poly_e || !poly_e->port) {
        ipc_unlock();
        return KERN_INVALID_NAME;
    }
    struct ipc_port *port = poly_e->port;

    struct ipc_entry *dest_e = ipc_entry_lookup(name);
    if (port->kobject_kind == IPC_PORT_REMOTE || (dest_e && dest_e->port && dest_e->port->kobject_kind == IPC_PORT_REMOTE)) {
        /* Never replace an unrelated name or manufacture a receive right on
         * a proxy. Validate the move before publishing the new alias. */
        int once = polyPoly == MACH_MSG_TYPE_MOVE_SEND_ONCE;
        unsigned required = once ? MACH_PORT_TYPE_SEND_ONCE : MACH_PORT_TYPE_SEND;
        if (dest_e && dest_e->port != port) { ipc_unlock(); return KERN_NAME_EXISTS; }
        if (port->kobject_kind != IPC_PORT_REMOTE || !(poly_e->type & required) ||
            (!once && polyPoly != MACH_MSG_TYPE_COPY_SEND && polyPoly != MACH_MSG_TYPE_MOVE_SEND) ||
            (once && dest_e && dest_e != poly_e)) { ipc_unlock(); return KERN_INVALID_RIGHT; }
        if (dest_e == poly_e && polyPoly != MACH_MSG_TYPE_COPY_SEND) { ipc_unlock(); return KERN_SUCCESS; }
        if (!dest_e) {
            unsigned index = name >> 8;
            if (index < 4 || index >= MAX_ENTRIES || g_entries[index].in_use) { ipc_unlock(); return KERN_INVALID_NAME; }
            dest_e = &g_entries[index];
            *dest_e = (struct ipc_entry){ .port = port, .generation = name & 0xff, .in_use = 1, .type = required };
            ipc_entry_note_used(index);
            if (!once) ++port->srights;
        }
        if (dest_e->urefs == UINT32_MAX) { ipc_unlock(); return KERN_UREFS_OVERFLOW; }
        ++dest_e->urefs;
        if (polyPoly != MACH_MSG_TYPE_COPY_SEND && !--poly_e->urefs) {
            ipc_entry_free(poly_e);
            if (!once) ipc_release_send_locked(port);
        }
        ipc_unlock();
        return KERN_SUCCESS;
    }
    /* Thread operations bind canonical names. An inserted alias must not
     * overwrite the live name of a different thread (or any occupied name). */
    if (dest_e && dest_e->port != port &&
        (port->kobject_kind == PORT_KOBJECT_THREAD ||
         (dest_e->port && dest_e->port->kobject_kind == PORT_KOBJECT_THREAD))) {
        ipc_unlock();
        return KERN_NAME_EXISTS;
    }
    /* A send-only IOKit client may gain a new name or a uref on the same
     * object. Never replace an occupied name or manufacture receive rights. */
    if ((port->iokit_owner || (dest_e && dest_e->port && dest_e->port->iokit_owner)) &&
        ((polyPoly != MACH_MSG_TYPE_COPY_SEND && polyPoly != MACH_MSG_TYPE_MOVE_SEND) ||
         !(poly_e->type & MACH_PORT_TYPE_SEND) ||
         (dest_e && dest_e->port != port))) {
        ipc_unlock();
        return KERN_INVALID_RIGHT;
    }
    /* XNU ipc_object_copyout_name: a name that already denotes something
     * else (a port set, a dead name, another port) is KERN_NAME_EXISTS.
     * Overwriting it gave a port-set entry a send right; when that port died
     * the entry became a dead name and the set's owner later failed with
     * KERN_INVALID_RIGHT ("error 17 while trying to free port set"). */
    if (dest_e && dest_e->port != port) {
        ipc_unlock();
        return KERN_NAME_EXISTS;
    }
    /* Check the source right before a new name is created, so a failed
     * insert leaves no typeless entry behind. */
    {
        int known = polyPoly == MACH_MSG_TYPE_MAKE_SEND || polyPoly == MACH_MSG_TYPE_COPY_SEND ||
                    polyPoly == MACH_MSG_TYPE_MOVE_RECEIVE || polyPoly == MACH_MSG_TYPE_MAKE_SEND_ONCE ||
                    (polyPoly == MACH_MSG_TYPE_MOVE_SEND && port->iokit_owner);
        int have = polyPoly == MACH_MSG_TYPE_COPY_SEND || polyPoly == MACH_MSG_TYPE_MOVE_SEND
                 ? (poly_e->type & MACH_PORT_TYPE_SEND) != 0
                 : (poly_e->type & MACH_PORT_TYPE_RECEIVE) != 0;
        if (!known || !have) {
            ipc_unlock();
            return known ? KERN_INVALID_RIGHT : KERN_INVALID_ARGUMENT;
        }
    }
    if (!dest_e) {
        /* Create entry with that name if available */
        uint32_t idx = name >> 8;
        uint32_t gen = name & 0xff;
        if (idx < MAX_ENTRIES && !g_entries[idx].in_use) {
            dest_e = &g_entries[idx];
            dest_e->in_use = 1;
            dest_e->generation = gen;
            ipc_entry_note_used(idx);
            dest_e->port = port;
            dest_e->type = MACH_PORT_TYPE_NONE;
            dest_e->urefs = 0;
            dest_e->dead_urefs = 0;
            if (port->iokit_owner) port->iokit_refs++;
        } else {
            ipc_unlock();
            return KERN_INVALID_NAME;
        }
    }

    if (polyPoly == MACH_MSG_TYPE_MOVE_SEND && port->iokit_owner) {
        dest_e->type |= MACH_PORT_TYPE_SEND;
        dest_e->urefs++;
        ipc_iokit_drop_client_send_locked(poly);
    } else if (polyPoly == MACH_MSG_TYPE_MAKE_SEND) {
        if (!(poly_e->type & MACH_PORT_TYPE_RECEIVE)) {
            ipc_unlock();
            return KERN_INVALID_RIGHT;
        }
        if (!(dest_e->type & MACH_PORT_TYPE_SEND)) port->srights++;
        dest_e->port = port;
        dest_e->type |= MACH_PORT_TYPE_SEND;
        dest_e->urefs++;
        port->mscount++;
    } else if (polyPoly == MACH_MSG_TYPE_COPY_SEND) {
        if (!(poly_e->type & MACH_PORT_TYPE_SEND)) {
            ipc_unlock();
            return KERN_INVALID_RIGHT;
        }
        if (!(dest_e->type & MACH_PORT_TYPE_SEND)) port->srights++;
        dest_e->port = port;
        dest_e->type |= MACH_PORT_TYPE_SEND;
        dest_e->urefs++;
    } else if (polyPoly == MACH_MSG_TYPE_MOVE_RECEIVE) {
        if (!(poly_e->type & MACH_PORT_TYPE_RECEIVE)) {
            ipc_unlock();
            return KERN_INVALID_RIGHT;
        }
        poly_e->type &= ~MACH_PORT_TYPE_RECEIVE;
        dest_e->port = port;
        dest_e->type |= MACH_PORT_TYPE_RECEIVE;
        if (poly_e->type == MACH_PORT_TYPE_NONE) ipc_entry_free(poly_e);
    } else if (polyPoly == MACH_MSG_TYPE_MAKE_SEND_ONCE) {
        if (!(poly_e->type & MACH_PORT_TYPE_RECEIVE)) {
            ipc_unlock();
            return KERN_INVALID_RIGHT;
        }
        dest_e->port = port;
        dest_e->type |= MACH_PORT_TYPE_SEND_ONCE;
        dest_e->urefs = 1;
        port->sorights++;
    } else {
        ipc_unlock();
        return KERN_INVALID_ARGUMENT;
    }

    ipc_unlock();
    return KERN_SUCCESS;
}

int ipc_port_extract_right(mach_port_t task, mach_port_name_t name, int desired_right, mach_port_t *poly, int *acquired) {
    (void)task;
    if (desired_right == MACH_MSG_TYPE_MAKE_SEND_ONCE && (!poly || !acquired)) return KERN_INVALID_ARGUMENT;
    if (!g_ipc_inited) ipc_init();
    ipc_lock();

    struct ipc_entry *e = ipc_entry_lookup(name);
    if (!e) {
        ipc_unlock();
        return KERN_INVALID_NAME;
    }

    if (e->port && e->port->kobject_kind == IPC_PORT_REMOTE) {
        int once = desired_right == MACH_MSG_TYPE_MOVE_SEND_ONCE;
        if (!poly || !acquired || !(e->type & (once ? MACH_PORT_TYPE_SEND_ONCE : MACH_PORT_TYPE_SEND)) ||
            (!once && desired_right != MACH_MSG_TYPE_COPY_SEND && desired_right != MACH_MSG_TYPE_MOVE_SEND)) {
            ipc_unlock(); return KERN_INVALID_RIGHT;
        }
        if (desired_right == MACH_MSG_TYPE_COPY_SEND) {
            if (e->urefs == UINT32_MAX) { ipc_unlock(); return KERN_UREFS_OVERFLOW; }
            ++e->urefs;
        }
        *poly = name;
        *acquired = once ? MACH_MSG_TYPE_PORT_SEND_ONCE : MACH_MSG_TYPE_PORT_SEND;
        ipc_unlock();
        return KERN_SUCCESS;
    }
    if (e->port && e->port->iokit_owner) {
        if (!poly || !acquired || !(e->type & MACH_PORT_TYPE_SEND) ||
            (desired_right != MACH_MSG_TYPE_COPY_SEND && desired_right != MACH_MSG_TYPE_MOVE_SEND)) {
            ipc_unlock();
            return KERN_INVALID_RIGHT;
        }
        if (desired_right == MACH_MSG_TYPE_COPY_SEND) e->urefs++;
        *poly = name;
        *acquired = MACH_MSG_TYPE_PORT_SEND;
        ipc_unlock();
        return KERN_SUCCESS;
    }
    if (desired_right == MACH_MSG_TYPE_MAKE_SEND_ONCE) {
        if (!(e->type & MACH_PORT_TYPE_RECEIVE) || !e->port) {
            ipc_unlock();
            return KERN_INVALID_RIGHT;
        }
        /* A send-once right always gets its own name, even in the receiver's space. */
        mach_port_t once = ipc_right_copyout(e->port, MACH_MSG_TYPE_PORT_SEND_ONCE);
        if (once == MACH_PORT_NULL) {
            ipc_unlock();
            return KERN_NO_SPACE;
        }
        e->port->sorights++;
        *poly = once;
        *acquired = MACH_MSG_TYPE_PORT_SEND_ONCE;
        ipc_unlock();
        return KERN_SUCCESS;
    }

    if (desired_right == MACH_MSG_TYPE_MAKE_SEND || desired_right == MACH_MSG_TYPE_COPY_SEND) {
        uint32_t needed = desired_right == MACH_MSG_TYPE_MAKE_SEND ? MACH_PORT_TYPE_RECEIVE : MACH_PORT_TYPE_SEND;
        if (!(e->type & needed)) {
            ipc_unlock();
            return KERN_INVALID_RIGHT;
        }
        if (!(e->type & MACH_PORT_TYPE_SEND)) e->port->srights++;
        if (desired_right == MACH_MSG_TYPE_MAKE_SEND) e->port->mscount++;
        e->type |= MACH_PORT_TYPE_SEND;
        e->urefs++;
        if (poly) *poly = name;
        if (acquired) *acquired = MACH_MSG_TYPE_PORT_SEND;
        ipc_unlock();
        return KERN_SUCCESS;
    }

    if (poly) *poly = name;
    if (acquired) *acquired = desired_right;
    ipc_unlock();
    return KERN_SUCCESS;
}

int ipc_port_type(mach_port_t task, mach_port_name_t name, int *ptype) {
    (void)task;
    if (!ptype) return KERN_INVALID_ARGUMENT;
    if (!g_ipc_inited) ipc_init();
    ipc_lock();

    struct ipc_entry *e = ipc_entry_lookup(name);
    if (!e) {
        ipc_unlock();
        return KERN_INVALID_NAME;
    }

    *ptype = (int)e->type;
    ipc_unlock();
    return KERN_SUCCESS;
}

/* Port sets of a port (task 016, w32): copies up to max names of the sets
 * the named port is a member of and returns how many were copied. Used by
 * the kevent machport notify to fire knotes registered on a port set.
 * Lock-free read: taking ipc_lock here (under kq_lock) deadlocked on
 * device against a thread holding ipc_lock and waiting for kq_lock.
 * Entries live in a static table; a stale read only delays a wakeup. */
uint32_t ipc_port_get_pset_names(mach_port_name_t name, uint32_t *out, uint32_t max) {
    if (!g_ipc_inited) ipc_init();
    struct ipc_entry *e = ipc_entry_lookup(name);
    if (!e || !e->port || !out) return 0;
    struct ipc_port *p = e->port;
    uint32_t n = __atomic_load_n(&p->pset_count, __ATOMIC_ACQUIRE);
    if (n > IPC_PORT_MAX_PSETS) n = IPC_PORT_MAX_PSETS;
    if (n > max) n = max;
    uint32_t got = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t set = __atomic_load_n(&p->pset_names[i], __ATOMIC_RELAXED);
        if (set) out[got++] = set;
    }
    return got;
}

/* First set only; kept for callers that predate multi-set membership. */
uint32_t ipc_port_get_pset_name(mach_port_name_t name) {
    uint32_t set = 0;
    return ipc_port_get_pset_names(name, &set, 1) ? set : 0;
}

int ipc_port_has_receive_right(mach_port_name_t name) {
    if (!g_ipc_inited) ipc_init();
    ipc_lock();
    struct ipc_entry *e = ipc_entry_lookup(name);
    int has = 0;
    if (e && (e->type & (MACH_PORT_TYPE_RECEIVE | MACH_PORT_TYPE_PORT_SET))) {
        has = 1;
    }
    /* Raw unlock (no hook drain): kevent_apply_changes calls this while
     * holding kq_lock, and draining would take kq_lock again. */
    ipc_unlock_raw();
    return has;
}

int ipc_port_names(mach_port_t task, mach_port_name_t **names, uint32_t *names_cnt, mach_port_type_t **types, uint32_t *types_cnt) {
    if (!names || !names_cnt || !types || !types_cnt) return KERN_INVALID_ARGUMENT;
    if (!g_ipc_inited) ipc_init();
    ipc_lock();

    uint32_t count = 0;
    for (int i = 1; i < MAX_ENTRIES; i++) {
        if (g_entries[i].in_use) count++;
    }

    uint64_t names_addr = 0;
    uint64_t types_addr = 0;
    size_t names_sz = count * sizeof(mach_port_name_t);
    size_t types_sz = count * sizeof(mach_port_type_t);
    if (names_sz == 0) names_sz = 16384;
    if (types_sz == 0) types_sz = 16384;

    ipc_unlock();
    mach_vm_allocate(task, &names_addr, names_sz, 1 /* ANYWHERE */);
    mach_vm_allocate(task, &types_addr, types_sz, 1 /* ANYWHERE */);
    ipc_lock();

    mach_port_name_t *out_n = (mach_port_name_t *)names_addr;
    mach_port_type_t *out_t = (mach_port_type_t *)types_addr;
    uint32_t idx = 0;
    for (int i = 1; i < MAX_ENTRIES && idx < count; i++) {
        if (g_entries[i].in_use) {
            out_n[idx] = (mach_port_name_t)((i << 8) | g_entries[i].generation);
            out_t[idx] = g_entries[i].type;
            idx++;
        }
    }

    *names = out_n;
    *names_cnt = idx;
    *types = out_t;
    *types_cnt = idx;

    ipc_unlock();
    return KERN_SUCCESS;
}

int ipc_port_get_refs(mach_port_t task, mach_port_name_t name, int right, uint32_t *refs) {
    (void)task;
    if (!refs) return KERN_INVALID_ARGUMENT;
    if (!g_ipc_inited) ipc_init();
    ipc_lock();

    struct ipc_entry *e = ipc_entry_lookup(name);
    if (!e) {
        ipc_unlock();
        return KERN_INVALID_NAME;
    }

    if (right == MACH_PORT_RIGHT_SEND) {
        *refs = (e->type & MACH_PORT_TYPE_SEND) ? e->urefs : 0;
    } else if (right == MACH_PORT_RIGHT_RECEIVE) {
        *refs = (e->type & MACH_PORT_TYPE_RECEIVE) ? 1 : 0;
    } else if (right == MACH_PORT_RIGHT_SEND_ONCE) {
        *refs = (e->type & MACH_PORT_TYPE_SEND_ONCE) ? 1 : 0;
    } else if (right == MACH_PORT_RIGHT_PORT_SET) {
        *refs = (e->type & MACH_PORT_TYPE_PORT_SET) ? 1 : 0;
    } else if (right == MACH_PORT_RIGHT_DEAD_NAME) {
        *refs = (e->type & MACH_PORT_TYPE_DEAD_NAME) ? e->dead_urefs : 0;
    } else {
        *refs = 0;
    }

    ipc_unlock();
    return KERN_SUCCESS;
}

int ipc_port_get_attributes(mach_port_t task, mach_port_name_t name, int flavor, void *info, uint32_t *cnt) {
    (void)task;
    if (!info || !cnt) return KERN_INVALID_ARGUMENT;
    if (!g_ipc_inited) ipc_init();
    ipc_lock();

    struct ipc_entry *e = ipc_entry_lookup(name);
    if (!e || !e->port) {
        ipc_unlock();
        return KERN_INVALID_NAME;
    }
    struct ipc_port *p = e->port;

    if (flavor == MACH_PORT_LIMITS_INFO) {
        if (*cnt < 1) { ipc_unlock(); return KERN_INVALID_ARGUMENT; }
        mach_port_limits_t *lim = (mach_port_limits_t *)info;
        lim->mpl_qlimit = p->qlimit;
        *cnt = 1;
    } else if (flavor == MACH_PORT_RECEIVE_STATUS) {
        if (!(e->type & MACH_PORT_TYPE_RECEIVE)) {
            ipc_unlock();
            return KERN_INVALID_RIGHT;
        }
        if (*cnt < sizeof(mach_port_status_t) / sizeof(uint32_t)) {
            ipc_unlock(); return KERN_INVALID_ARGUMENT;
        }
        mach_port_status_t *s = (mach_port_status_t *)info;
        s->mps_pset = p->pset_count; /* XNU: number of containing sets */
        s->mps_seqno = p->seqno;
        s->mps_qlimit = p->qlimit;
        s->mps_msgcount = p->msgcount;
        s->mps_mscount = p->mscount;
        s->mps_srights = p->srights;
        s->mps_sorights = p->sorights;
        s->mps_nsrequest = ipc_desc_load_port((const uint8_t *)p->nsrequest) != NULL;
        s->mps_flags = 0;
        *cnt = sizeof(mach_port_status_t) / sizeof(uint32_t);
    } else if (flavor == MACH_PORT_GUARD_INFO) {
        uint64_t *g = (uint64_t *)info;
        *g = p->guard;
    }

    ipc_unlock();
    return KERN_SUCCESS;
}

int ipc_port_set_attributes(mach_port_t task, mach_port_name_t name, int flavor, void *info, uint32_t cnt) {
    (void)task; (void)cnt;
    if (!info) return KERN_INVALID_ARGUMENT;
    if (!g_ipc_inited) ipc_init();
    ipc_lock();

    struct ipc_entry *e = ipc_entry_lookup(name);
    if (!e || !e->port) {
        ipc_unlock();
        return KERN_INVALID_NAME;
    }
    struct ipc_port *p = e->port;

    if (flavor == MACH_PORT_LIMITS_INFO) {
        mach_port_limits_t *lim = (mach_port_limits_t *)info;
        p->qlimit = lim->mpl_qlimit;
        if (p->relay_exports) relay_queue_space_locked(p);
    }

    ipc_unlock();
    return KERN_SUCCESS;
}

int ipc_port_set_context(mach_port_t task, mach_port_name_t name, uint64_t context) {
    (void)task;
    if (!g_ipc_inited) ipc_init();
    ipc_lock();
    struct ipc_entry *e = ipc_entry_lookup(name);
    if (!e || !e->port) {
        ipc_unlock();
        return KERN_INVALID_NAME;
    }
    e->port->context = context;
    ipc_unlock();
    return KERN_SUCCESS;
}

int ipc_port_get_context(mach_port_t task, mach_port_name_t name, uint64_t *context) {
    (void)task;
    if (!context) return KERN_INVALID_ARGUMENT;
    if (!g_ipc_inited) ipc_init();
    ipc_lock();
    struct ipc_entry *e = ipc_entry_lookup(name);
    if (!e || !e->port) {
        ipc_unlock();
        return KERN_INVALID_NAME;
    }
    *context = e->port->context;
    ipc_unlock();
    return KERN_SUCCESS;
}

int ipc_port_guard(mach_port_t task, mach_port_name_t name, uint64_t guard, int strict) {
    (void)task; (void)strict;
    if (!g_ipc_inited) ipc_init();
    ipc_lock();
    struct ipc_entry *e = ipc_entry_lookup(name);
    if (!e || !e->port) {
        ipc_unlock();
        return KERN_INVALID_NAME;
    }
    if (e->port->guarded) {
        ipc_unlock();
        return KERN_INVALID_ARGUMENT;
    }
    e->port->guard = guard;
    e->port->guarded = 1;
    e->port->context = guard; /* XNU: the guard lives in ip_context, so it is also the trailer msgh_context
                               * (libxpc finds the connection of an async reply that way, 0x197fa287c). */
    ipc_unlock();
    return KERN_SUCCESS;
}

int ipc_port_unguard(mach_port_t task, mach_port_name_t name, uint64_t guard) {
    (void)task;
    if (!g_ipc_inited) ipc_init();
    ipc_lock();
    struct ipc_entry *e = ipc_entry_lookup(name);
    if (!e || !e->port) {
        ipc_unlock();
        return KERN_INVALID_NAME;
    }
    if (e->port->guarded && e->port->guard != guard) {
        ipc_unlock();
        return KERN_INVALID_ARGUMENT;
    }
    e->port->guard = 0;
    e->port->guarded = 0;
    e->port->context = 0;
    ipc_unlock();
    return KERN_SUCCESS;
}

int ipc_port_guard_with_flags(mach_port_t task, mach_port_name_t name, uint64_t guard, uint64_t flags) {
    (void)task;
    if (!g_ipc_inited) ipc_init();
    ipc_lock();
    struct ipc_entry *e = ipc_entry_lookup(name);
    if (!e || !e->port) {
        ipc_unlock();
        return KERN_INVALID_NAME;
    }
    if (e->port->guarded) {
        ipc_unlock();
        return KERN_INVALID_ARGUMENT;
    }
    e->port->guard = guard;
    e->port->context = guard; /* XNU: guard == ip_context */
    e->port->guarded = 1;
    e->port->guard_flags = (uint32_t)flags;
    ipc_unlock();
    return KERN_SUCCESS;
}

int ipc_port_swap_guard(mach_port_t task, mach_port_name_t name, uint64_t old_guard, uint64_t new_guard) {
    (void)task;
    if (!g_ipc_inited) ipc_init();
    ipc_lock();
    struct ipc_entry *e = ipc_entry_lookup(name);
    if (!e || !e->port) {
        ipc_unlock();
        return KERN_INVALID_NAME;
    }
    if (e->port->guarded && e->port->guard != old_guard) {
        ipc_unlock();
        return KERN_INVALID_ARGUMENT;
    }
    e->port->guard = new_guard;
    e->port->guarded = 1;
    ipc_unlock();
    return KERN_SUCCESS;
}

static int ipc_port_insert_member_locked(mach_port_name_t name, mach_port_name_t pset) {
    struct ipc_entry *me = ipc_entry_lookup(name);
    struct ipc_entry *se = ipc_entry_lookup(pset);
    if (!me || !(me->type & MACH_PORT_TYPE_RECEIVE)) {
        return KERN_INVALID_NAME;
    }
    if (!se || !(se->type & MACH_PORT_TYPE_PORT_SET)) {
        return KERN_INVALID_NAME;
    }

    struct ipc_port *member_p = me->port;
    if (ipc_port_in_pset(member_p, pset)) {
        if (g_ipc_trace) {
            ipc_print_str("[ipc] insert_member member=0x");
            ipc_print_hex(name);
            ipc_print_str(" pset=0x");
            ipc_print_hex(pset);
            ipc_print_str(" already in set\n");
        }
        return KERN_ALREADY_IN_SET;
    }
    if (member_p->pset_count >= IPC_PORT_MAX_PSETS) {
        ipc_print_str("[ipc] insert_member: port in too many sets member=0x");
        ipc_print_hex(name);
        ipc_print_str("\n");
        return KERN_NO_SPACE;
    }

    member_p->pset_names[member_p->pset_count] = pset;
    __atomic_store_n(&member_p->pset_count, member_p->pset_count + 1, __ATOMIC_RELEASE);
    if (g_ipc_trace) {
        ipc_print_str("[ipc] insert_member member=0x");
        ipc_print_hex(name);
        ipc_print_str(" pset=0x");
        ipc_print_hex(pset);
        ipc_print_str(" nsets=");
        ipc_print_uint(member_p->pset_count);
        ipc_print_str("\n");
    }
    /* XNU: a member with queued messages makes the set ready at once, so a
     * receiver already blocked on the set and a set knote must both see it. */
    if (member_p->queue_head) {
        ipc_enqueue_hook_deferred(name, member_p->queue_head->size);
        ipc_notify_all();
    }
    return KERN_SUCCESS;
}

int ipc_port_insert_member(mach_port_t task, mach_port_name_t name, mach_port_name_t pset) {
    (void)task;
    if (!g_ipc_inited) ipc_init();
    ipc_lock();
    int kr = ipc_port_insert_member_locked(name, pset);
    ipc_unlock();
    return kr;
}

int ipc_port_extract_member(mach_port_t task, mach_port_name_t name, mach_port_name_t pset) {
    (void)task;
    if (!g_ipc_inited) ipc_init();
    ipc_lock();

    struct ipc_entry *me = ipc_entry_lookup(name);
    struct ipc_entry *se = ipc_entry_lookup(pset);
    if (!me || !(me->type & MACH_PORT_TYPE_RECEIVE)) {
        ipc_unlock();
        return KERN_INVALID_NAME;
    }
    if (!se || !(se->type & MACH_PORT_TYPE_PORT_SET)) {
        ipc_unlock();
        return KERN_INVALID_NAME;
    }

    if (!ipc_port_pset_remove(me->port, pset)) {
        ipc_unlock();
        return KERN_NOT_IN_SET;
    }
    ipc_unlock();
    return KERN_SUCCESS;
}

/* XNU mach_port_move_member: leave every set, then join `after` (if any). */
int ipc_port_move_member(mach_port_t task, mach_port_name_t member, mach_port_name_t after) {
    (void)task;
    if (!g_ipc_inited) ipc_init();
    ipc_lock();
    struct ipc_entry *me = ipc_entry_lookup(member);
    if (!me || !(me->type & MACH_PORT_TYPE_RECEIVE) || !me->port) {
        ipc_unlock();
        return KERN_INVALID_NAME;
    }
    if (after != MACH_PORT_NULL) {
        struct ipc_entry *se = ipc_entry_lookup(after);
        if (!se || !(se->type & MACH_PORT_TYPE_PORT_SET)) {
            ipc_unlock();
            return KERN_INVALID_NAME;
        }
    }
    ipc_port_pset_clear(me->port);
    if (g_ipc_trace) {
        ipc_print_str("[ipc] move_member member=0x");
        ipc_print_hex(member);
        ipc_print_str(" pset=0x");
        ipc_print_hex(after);
        ipc_print_str("\n");
    }
    int kr = after == MACH_PORT_NULL ? KERN_SUCCESS : ipc_port_insert_member_locked(member, after);
    ipc_unlock();
    return kr;
}

/* Validate and take the notification right for a request that fires at once.
 * Returns the port to notify, NULL with *kr set on error. */
static struct ipc_port *ipc_take_immediate_notify_locked(mach_port_name_t notify, int poly, int *kr) {
    struct ipc_entry *ne = ipc_entry_lookup(notify);
    if (!ne || !ne->port ||
        !((poly == MACH_MSG_TYPE_MAKE_SEND_ONCE && (ne->type & MACH_PORT_TYPE_RECEIVE)) ||
          (poly == MACH_MSG_TYPE_MOVE_SEND_ONCE && (ne->type & MACH_PORT_TYPE_SEND_ONCE)))) {
        *kr = KERN_INVALID_RIGHT;
        return NULL;
    }
    struct ipc_port *np = ne->port;
    if (np->kobject_kind == IPC_PORT_REMOTE) {
        *kr = KERN_NOT_SUPPORTED;
        return NULL;
    }
    if (poly == MACH_MSG_TYPE_MAKE_SEND_ONCE) np->sorights++;
    else {
        ne->type &= ~MACH_PORT_TYPE_SEND_ONCE;
        if (!ne->type) ipc_entry_free(ne);
    }
    return np;
}

int ipc_port_request_notification(mach_port_t task, mach_port_name_t name, int id, uint32_t sync, mach_port_t notify, int poly, mach_port_t *previous) {
    (void)task;
    if (!g_ipc_inited) ipc_init();
    ipc_lock();

    struct ipc_entry *e = ipc_entry_lookup(name);
    /* XNU ipc_right_request_alloc: a DEAD_NAME request with sync != 0 (and
     * any SEND_POSSIBLE request) on a name that is already dead delivers the
     * dead-name notification at once and adds a dead-name uref. libdispatch
     * passes sync = 1 and silently drops KERN_INVALID_NAME/RIGHT, so an
     * error here leaves a dispatch_mach / XPC peer that never learns the
     * port died. */
    if (e && (e->type & MACH_PORT_TYPE_DEAD_NAME) &&
        (id == MACH_NOTIFY_DEAD_NAME || id == MACH_NOTIFY_SEND_POSSIBLE)) {
        int kr = KERN_SUCCESS;
        if (previous) *previous = MACH_PORT_NULL;
        if (notify == MACH_PORT_NULL) {
            ipc_unlock();
            return KERN_SUCCESS;
        }
        if (id == MACH_NOTIFY_DEAD_NAME && !sync) {
            ipc_unlock();
            return KERN_INVALID_ARGUMENT;
        }
        struct ipc_port *np = ipc_take_immediate_notify_locked(notify, poly, &kr);
        if (np) {
            e->dead_urefs++;
            ipc_notify_port_locked(np, MACH_NOTIFY_DEAD_NAME, name);
        }
        ipc_unlock();
        return kr;
    }
    /* XNU: SEND_POSSIBLE with sync fires at once when the port is not full.
     * A local queue never refuses a sender that asked to be notified, so it
     * always fires. Relay proxies cannot see the peer's queue: unchanged. */
    if (e && e->port && id == MACH_NOTIFY_SEND_POSSIBLE && sync && notify != MACH_PORT_NULL &&
        e->port->kobject_kind != IPC_PORT_REMOTE &&
        (e->type & (MACH_PORT_TYPE_SEND | MACH_PORT_TYPE_SEND_ONCE | MACH_PORT_TYPE_RECEIVE))) {
        int kr = KERN_SUCCESS;
        if (previous) *previous = MACH_PORT_NULL;
        struct ipc_port *np = ipc_take_immediate_notify_locked(notify, poly, &kr);
        if (np) ipc_notify_port_locked(np, MACH_NOTIFY_SEND_POSSIBLE, name);
        ipc_unlock();
        return kr;
    }
    if (!e || !e->port) {
        ipc_unlock();
        return KERN_INVALID_NAME;
    }
    struct ipc_port *p = e->port;

    if (previous) *previous = MACH_PORT_NULL;
    if (id == MACH_NOTIFY_NO_SENDERS || id == MACH_NOTIFY_DEAD_NAME) {
        struct ipc_entry *ne = ipc_entry_lookup(notify);
        /* Kernel notification audit trailers originate in the target space.
         * Phase 1 supports local notification receivers for remote ports. */
        if (ne && ne->port && ne->port->kobject_kind == IPC_PORT_REMOTE) {
            ipc_unlock(); return KERN_NOT_SUPPORTED;
        }
        if ((id == MACH_NOTIFY_NO_SENDERS && !(e->type & MACH_PORT_TYPE_RECEIVE)) ||
            (notify && (!ne || !ne->port ||
                        !((poly == MACH_MSG_TYPE_MAKE_SEND_ONCE && (ne->type & MACH_PORT_TYPE_RECEIVE)) ||
                          (poly == MACH_MSG_TYPE_MOVE_SEND_ONCE && (ne->type & MACH_PORT_TYPE_SEND_ONCE)))))) {
            ipc_unlock();
            return KERN_INVALID_RIGHT;
        }
        uint32_t *request = id == MACH_NOTIFY_NO_SENDERS ? p->nsrequest : e->dnrequest;
        struct ipc_port *old = ipc_desc_load_port((const uint8_t *)request);
        if (old && previous) {
            *previous = ipc_right_copyout(old, MACH_MSG_TYPE_PORT_SEND_ONCE);
            if (!*previous) { ipc_unlock(); return KERN_NO_SPACE; }
        } else if (old) ipc_send_once_notify_port_locked(old);
        ipc_desc_store_port((uint8_t *)request, ne ? ne->port : NULL);
        if (ne) {
            if (poly == MACH_MSG_TYPE_MAKE_SEND_ONCE) ne->port->sorights++;
            else {
                ne->type &= ~MACH_PORT_TYPE_SEND_ONCE;
                if (!ne->type) ipc_entry_free(ne);
            }
        }
        if (id == MACH_NOTIFY_NO_SENDERS && !p->srights && sync <= p->mscount)
            ipc_notify_port_locked(ipc_take_request(request), id, p->mscount);
    }

    ipc_unlock();
    return KERN_SUCCESS;
}

int ipc_port_set_mscount(mach_port_t task, mach_port_name_t name, uint32_t mscount) {
    (void)task;
    if (!g_ipc_inited) ipc_init();
    ipc_lock();
    struct ipc_entry *e = ipc_entry_lookup(name);
    if (!e || !e->port) {
        ipc_unlock();
        return KERN_INVALID_NAME;
    }
    e->port->mscount = mscount;
    ipc_unlock();
    return KERN_SUCCESS;
}

int ipc_port_kernel_object(mach_port_t task, mach_port_name_t name, uint32_t *kobject_type, uint64_t *kobject_addr) {
    (void)task;
    if (!g_ipc_inited) ipc_init();
    ipc_lock();
    struct ipc_entry *e = ipc_entry_lookup(name);
    if (!e || !e->port) {
        ipc_unlock();
        return KERN_INVALID_NAME;
    }
    if (kobject_type) *kobject_type = e->port->kobject_kind;
    if (kobject_addr) *kobject_addr = 0;
    ipc_unlock();
    return KERN_SUCCESS;
}

/* mk_timer implementation */
mach_port_name_t ipc_mk_timer_create(void) {
    if (!g_ipc_inited) ipc_init();
    ipc_lock();
    mach_port_name_t name = 0;
    struct ipc_entry *e = ipc_entry_new(&name);
    if (!e) {
        ipc_unlock();
        return MACH_PORT_NULL;
    }
    struct ipc_port *p = ipc_port_new(PORT_KOBJECT_TIMER);
    if (!p) {
        ipc_entry_free(e);
        ipc_unlock();
        return MACH_PORT_NULL;
    }
    e->port = p;
    e->type = MACH_PORT_TYPE_RECEIVE;
    ipc_unlock();
    return name;
}

int ipc_mk_timer_destroy(mach_port_name_t name) {
    return ipc_port_destroy(ipc_task_self(), name);
}

int ipc_mk_timer_arm(mach_port_name_t name, uint64_t deadline) {
    if (!g_ipc_inited) ipc_init();
    ipc_lock();
    struct ipc_entry *e = ipc_entry_lookup(name);
    if (!e || !e->port || e->port->kobject_kind != PORT_KOBJECT_TIMER) {
        ipc_unlock();
        return KERN_INVALID_NAME;
    }
    /* A later deadline on an armed timer cannot make any sleeper wake
     * earlier; it rechecks at the old deadline and sleeps again. */
    struct ipc_port *tp = e->port;
    int wake = !tp->timer_armed || deadline < tp->timer_deadline;
    tp->timer_deadline = deadline;
    tp->timer_armed = 1;
    if (wake) ipc_notify_all();
    ipc_unlock();
    return KERN_SUCCESS;
}

int ipc_mk_timer_arm_leeway(mach_port_name_t name, uint64_t flags, uint64_t deadline, uint64_t leeway) {
    (void)flags; (void)leeway;
    return ipc_mk_timer_arm(name, deadline);
}

int ipc_mk_timer_cancel(mach_port_name_t name, uint64_t *result_time) {
    if (!g_ipc_inited) ipc_init();
    ipc_lock();
    struct ipc_entry *e = ipc_entry_lookup(name);
    if (!e || !e->port || e->port->kobject_kind != PORT_KOBJECT_TIMER) {
        ipc_unlock();
        return KERN_INVALID_NAME;
    }
    /* XNU mk_timer_cancel reports the cancelled deadline, or 0 when idle. */
    uint64_t armed_deadline = e->port->timer_armed ? e->port->timer_deadline : 0;
    e->port->timer_armed = 0;
    /* Drain unconsumed timer expiry messages */
    struct ipc_kmsg *prev = NULL;
    struct ipc_kmsg *cur = e->port->queue_head;
    while (cur) {
        mach_msg_header_t *h = (mach_msg_header_t *)cur->data;
        if (h->msgh_id == 0) {
            struct ipc_kmsg *del = cur;
            if (prev) prev->next = cur->next;
            else e->port->queue_head = cur->next;
            if (e->port->queue_tail == del) e->port->queue_tail = prev;
            cur = cur->next;
            kmsg_free(del);
            e->port->msgcount--;
        } else {
            prev = cur;
            cur = cur->next;
        }
    }
    if (result_time) *result_time = armed_deadline;
    ipc_unlock();
    return KERN_SUCCESS;
}

static void ipc_fire_timer_locked(struct ipc_port *p, mach_port_name_t port_name) {
    p->timer_armed = 0;
    struct ipc_kmsg *kmsg = kmsg_alloc(24);
    if (!kmsg) return;
    mach_msg_header_t *h = (mach_msg_header_t *)kmsg->data;
    h->msgh_bits = MACH_MSGH_BITS(0, 0);
    h->msgh_size = 24;
    h->msgh_remote_port = MACH_PORT_NULL;
    h->msgh_local_port = port_name;
    h->msgh_voucher_port = MACH_PORT_NULL;
    h->msgh_id = 0;

    if (p->queue_tail) {
        p->queue_tail->next = kmsg;
        p->queue_tail = kmsg;
    } else {
        p->queue_head = kmsg;
        p->queue_tail = kmsg;
    }
    p->msgcount++;
    /* M7: deferred out of ipc_lock (the hook takes kq_lock then wq_lock). */
    ipc_enqueue_hook_deferred(port_name, 24);
}

/* Check deadlines of a port or port set */
static void ipc_check_timers_locked(struct ipc_entry *e, mach_port_name_t name, uint64_t now) {
    if (e->type & MACH_PORT_TYPE_RECEIVE) {
        struct ipc_port *p = e->port;
        if (p && p->kobject_kind == PORT_KOBJECT_TIMER && p->timer_armed && now >= p->timer_deadline) {
            ipc_fire_timer_locked(p, name);
        }
    } else if (e->type & MACH_PORT_TYPE_PORT_SET) {
        for (uint32_t i = 1; i <= g_entry_peak; i++) {
            if (g_entries[i].in_use && (g_entries[i].type & MACH_PORT_TYPE_RECEIVE) && g_entries[i].port) {
                struct ipc_port *p = g_entries[i].port;
                if (p->kobject_kind == PORT_KOBJECT_TIMER && ipc_port_in_pset(p, name) && p->timer_armed && now >= p->timer_deadline) {
                    mach_port_name_t mname = (mach_port_name_t)((i << 8) | g_entries[i].generation);
                    ipc_fire_timer_locked(p, mname);
                }
            }
        }
    }
}

static uint64_t ipc_earliest_timer_locked(struct ipc_entry *e, mach_port_name_t name) {
    uint64_t earliest = 0;
    if (e->type & MACH_PORT_TYPE_RECEIVE) {
        struct ipc_port *p = e->port;
        if (p && p->kobject_kind == PORT_KOBJECT_TIMER && p->timer_armed) {
            earliest = p->timer_deadline;
        }
    } else if (e->type & MACH_PORT_TYPE_PORT_SET) {
        for (uint32_t i = 1; i <= g_entry_peak; i++) {
            if (g_entries[i].in_use && (g_entries[i].type & MACH_PORT_TYPE_RECEIVE) && g_entries[i].port) {
                struct ipc_port *p = g_entries[i].port;
                if (p->kobject_kind == PORT_KOBJECT_TIMER && ipc_port_in_pset(p, name) && p->timer_armed) {
                    if (earliest == 0 || p->timer_deadline < earliest) {
                        earliest = p->timer_deadline;
                    }
                }
            }
        }
    }
    return earliest;
}

/* Register under the same lock that protects launchd's namespace. An early
 * ipc_init may precede __libkernel_init's environment setup. */
static void ipc_publish_cas_display_locked(void) {
    static int registered;
    if (registered) return;
#ifndef __APPLE__
    if (!cas_display_enabled || !cas_display_register_locked || !cas_display_process_msg) return;
#endif
    if (!cas_display_enabled()) return;
    struct ipc_port *port = ipc_port_new(PORT_KOBJECT_CAS_DISPLAY);
    if (!port) return;
    mach_port_name_t name = ipc_right_copyout(port, MACH_MSG_TYPE_PORT_SEND);
    if (name) {
        registered = cas_display_register_locked(name);
        ipc_entry_free(ipc_entry_lookup(name)); /* registration retained the port */
    }
    if (!registered) port->in_use = 0;
}

/* Core Messaging */
static unsigned ipc_delivered_type(unsigned disp) {
    switch (disp) {
        case MACH_MSG_TYPE_MOVE_SEND_ONCE: case MACH_MSG_TYPE_MAKE_SEND_ONCE: return MACH_MSG_TYPE_PORT_SEND_ONCE;
        case MACH_MSG_TYPE_MOVE_SEND: case MACH_MSG_TYPE_COPY_SEND: case MACH_MSG_TYPE_MAKE_SEND: return MACH_MSG_TYPE_PORT_SEND;
        default: return disp;
    }
}

/* Preflight every use of the same name together, before consuming any of
 * them. A duplicate MOVE_RECEIVE must not manufacture another receiver.
 * The scratch is serialized by ipc_lock; the per-message bitmap avoids
 * clearing a copy of the entire namespace on every send. */
static int ipc_check_disposition(mach_port_name_t name, unsigned disp, uint32_t *seen) {
    if (name == MACH_PORT_NULL || name == MACH_PORT_DEAD) return 1;
    struct ipc_entry *e = ipc_entry_lookup(name);
    if (!e || !e->port) return 0;
    static struct { uint32_t type, sends; } available[MAX_ENTRIES];
    unsigned i = e == &g_host_entry ? 0 : (unsigned)(e - g_entries);
    uint32_t mask = 1u << (i % 32);
    if (!(seen[i / 32] & mask)) {
        seen[i / 32] |= mask;
        available[i].type = e->type;
        available[i].sends = e->urefs;
    }
    switch (disp) {
        case MACH_MSG_TYPE_MAKE_SEND: case MACH_MSG_TYPE_MAKE_SEND_ONCE:
            return !!(available[i].type & MACH_PORT_TYPE_RECEIVE);
        case MACH_MSG_TYPE_MOVE_RECEIVE:
            if (!(available[i].type & MACH_PORT_TYPE_RECEIVE)) return 0;
            available[i].type &= ~MACH_PORT_TYPE_RECEIVE;
            return 1;
        case MACH_MSG_TYPE_COPY_SEND: case MACH_MSG_TYPE_MOVE_SEND:
            if (!(available[i].type & MACH_PORT_TYPE_SEND) || !available[i].sends) return 0;
            if (disp == MACH_MSG_TYPE_MOVE_SEND) available[i].sends--;
            return 1;
        case MACH_MSG_TYPE_MOVE_SEND_ONCE:
            if (!(available[i].type & MACH_PORT_TYPE_SEND_ONCE)) return 0;
            available[i].type &= ~MACH_PORT_TYPE_SEND_ONCE;
            return 1;
        default: return 0;
    }
}

/* At this point all dispositions have been checked, including repeated uses
 * of one name. Ordinary send urefs share a single right in the space; each
 * queued message independently owns its copy. */
static struct ipc_port *ipc_copyin_right(struct ipc_entry *e, unsigned disp, struct ipc_port *dest) {
    if (!e) return NULL;
    struct ipc_port *p = e->port;
    if (p->iokit_owner) p->iokit_refs++;
    switch (disp) {
        case MACH_MSG_TYPE_MOVE_RECEIVE: ipc_move_receive_locked(e, dest); break;
        case MACH_MSG_TYPE_MAKE_SEND_ONCE: p->sorights++; break;
        case MACH_MSG_TYPE_MOVE_SEND_ONCE:
            e->type &= ~MACH_PORT_TYPE_SEND_ONCE;
            if (!e->type) ipc_entry_free(e);
            break;
        case MACH_MSG_TYPE_MOVE_SEND:
            if (--e->urefs) p->srights++;
            else {
                e->type &= ~MACH_PORT_TYPE_SEND;
                if (!e->type) ipc_entry_free(e);
            }
            break;
        case MACH_MSG_TYPE_MAKE_SEND: p->mscount++; /* fall through */
        case MACH_MSG_TYPE_COPY_SEND: p->srights++; break;
    }
    return p;
}

static mach_port_name_t ipc_copyout_owned(struct ipc_port *p, unsigned type) {
    mach_port_name_t name = ipc_right_copyout(p, type);
    if (name && type == MACH_MSG_TYPE_PORT_SEND) {
        if (ipc_entry_lookup(name)->urefs > 1) ipc_release_send_locked(p); /* coalesced */
        ipc_iokit_release_locked(p);
    }
    return name;
}

static int ipc_validate_transfer(const mach_msg_header_t *h, struct ipc_port *dest, int *circular) {
    uint32_t seen[MAX_ENTRIES / 32] = {0};
    if (!ipc_check_disposition(h->msgh_remote_port, MACH_MSGH_BITS_REMOTE(h->msgh_bits), seen) ||
        !ipc_check_disposition(h->msgh_local_port, MACH_MSGH_BITS_LOCAL(h->msgh_bits), seen))
        return MACH_SEND_INVALID_RIGHT;
    if (!(h->msgh_bits & MACH_MSGH_BITS_COMPLEX)) return MACH_MSG_SUCCESS;
    const mach_msg_base_t *base = (const void *)h;
    const uint8_t *desc = (const uint8_t *)(base + 1);
    for (uint32_t i = 0; i < base->body.msgh_descriptor_count; ++i) {
        if (desc[11] == MACH_MSG_PORT_DESCRIPTOR || desc[11] == MACH_MSG_GUARDED_PORT_DESCRIPTOR) {
            mach_port_t name = *(const mach_port_t *)desc;
            if (!ipc_check_disposition(name, desc[10], seen)) return MACH_SEND_INVALID_RIGHT;
            if (desc[10] == MACH_MSG_TYPE_MOVE_RECEIVE) {
                struct ipc_port *moved = ipc_port_from_name(name);
                for (struct ipc_port *p = dest; p; p = p->receive_destination)
                    if (p == moved) { *circular = 1; break; }
            }
        }
        desc += ipc_descriptor_size(desc[11]);
    }
    return MACH_MSG_SUCCESS;
}

/* Allocate all OOL copies before consuming any rights or sender mappings.
 * These VM functions only map/unmap this process's memory. Keeping the IPC
 * transaction locked also prevents a port from dying and being recycled
 * between translating a descriptor and publishing the message. */
static int ipc_prepare_ool(struct ipc_kmsg *k) {
    mach_msg_base_t *base = (void *)k->data;
    uint8_t *begin = (uint8_t *)(base + 1), *desc = begin;
    for (uint32_t i = 0; i < base->body.msgh_descriptor_count; ++i) {
        if (desc[11] == MACH_MSG_OOL_DESCRIPTOR || desc[11] == MACH_MSG_OOL_VOLATILE_DESCRIPTOR) {
            uint32_t size = *(uint32_t *)(desc + 12);
            uint64_t source, copy = 0;
            memcpy(&source, desc, sizeof(source));
            if (size && mach_vm_allocate(0x103, &copy, size, 1)) {
                for (uint8_t *p = begin; p < desc; p += ipc_descriptor_size(p[11])) {
                    if (p[11] != MACH_MSG_OOL_DESCRIPTOR && p[11] != MACH_MSG_OOL_VOLATILE_DESCRIPTOR) continue;
                    memcpy(&copy, p, sizeof(copy));
                    if (copy) mach_vm_deallocate(0x103, copy, *(uint32_t *)(p + 12));
                }
                return MACH_SEND_NO_BUFFER;
            }
            if (source && copy) memcpy((void *)(uintptr_t)copy, (const void *)(uintptr_t)source, size);
            memcpy(desc, &copy, sizeof(copy));
        }
        desc += ipc_descriptor_size(desc[11]);
    }
    return MACH_MSG_SUCCESS;
}

#include "ipc_relay.h"

static int trust_bridge_intercept_locked(mach_msg_header_t *, uint32_t, struct ipc_port *, int *);
static int ipc_send_locked_opt(mach_msg_header_t *hdr, uint32_t send_size, uint64_t option, int intercept);

static int ipc_send_locked(mach_msg_header_t *hdr, uint32_t send_size, uint64_t option) {
    return ipc_send_locked_opt(hdr, send_size, option, 1);
}

static int ipc_send_locked_opt(mach_msg_header_t *hdr, uint32_t send_size, uint64_t option, int intercept) {
    (void)option;
    if (send_size < sizeof(mach_msg_header_t)) {
        return MACH_SEND_MSG_TOO_SMALL;
    }

    mach_port_name_t dest_name = hdr->msgh_remote_port;
    if (dest_name == 0) {
        return MACH_SEND_INVALID_DEST;
    }

    /* Validate destination rights in table */
    struct ipc_entry *dest_e = NULL;
    struct ipc_port *dest_p = NULL;
    int dest_is_dead = (dest_name == 0 || dest_name == MACH_PORT_DEAD);

    if (!dest_is_dead) {
        dest_e = ipc_entry_lookup(dest_name);
        if (!dest_e) {
            dest_is_dead = 1;
        } else if (dest_e->type & MACH_PORT_TYPE_DEAD_NAME) {
            dest_is_dead = 1;
        } else {
            dest_p = dest_e->port;
            if (!dest_p || (!dest_p->has_receive_right && !dest_p->receive_destination &&
                            dest_p->kobject_kind == PORT_KOBJECT_NONE)) {
                dest_is_dead = 1;
            }
        }
    }

    uint32_t remote_disp = MACH_MSGH_BITS_REMOTE(hdr->msgh_bits);
    if (remote_disp == MACH_MSG_TYPE_COPY_SEND || remote_disp == MACH_MSG_TYPE_MOVE_SEND) {
        if (!dest_is_dead && !(dest_e->type & MACH_PORT_TYPE_SEND)) return MACH_SEND_INVALID_RIGHT;
        if (dest_e && !(dest_e->type & (MACH_PORT_TYPE_SEND | MACH_PORT_TYPE_DEAD_NAME))) return MACH_SEND_INVALID_RIGHT;
    } else if (remote_disp == MACH_MSG_TYPE_MOVE_SEND_ONCE) {
        if (!dest_is_dead && !(dest_e->type & MACH_PORT_TYPE_SEND_ONCE)) return MACH_SEND_INVALID_RIGHT;
        if (dest_e && !(dest_e->type & (MACH_PORT_TYPE_SEND_ONCE | MACH_PORT_TYPE_DEAD_NAME))) return MACH_SEND_INVALID_RIGHT;
    } else if (remote_disp == MACH_MSG_TYPE_MAKE_SEND || remote_disp == MACH_MSG_TYPE_MAKE_SEND_ONCE) {
        if (dest_is_dead || !dest_e || !(dest_e->type & MACH_PORT_TYPE_RECEIVE)) return MACH_SEND_INVALID_RIGHT;
    } else {
        return MACH_SEND_INVALID_RIGHT;
    }

    /* Reply port validation */
    mach_port_name_t reply_name = hdr->msgh_local_port;
    struct ipc_entry *reply_e = NULL;
    uint32_t local_disp = MACH_MSGH_BITS_LOCAL(hdr->msgh_bits);
    if (reply_name != MACH_PORT_NULL) {
        reply_e = ipc_entry_lookup(reply_name);
        if (!reply_e) return MACH_SEND_INVALID_REPLY;
        if (dest_p && dest_p->kobject_kind && reply_e->port && reply_e->port->iokit_owner)
            return MACH_SEND_INVALID_REPLY; /* synchronous kernel reply needs a receiver */
        if (local_disp == MACH_MSG_TYPE_MAKE_SEND_ONCE || local_disp == MACH_MSG_TYPE_MAKE_SEND) {
            if (!(reply_e->type & MACH_PORT_TYPE_RECEIVE)) return MACH_SEND_INVALID_REPLY;
        } else if (local_disp == MACH_MSG_TYPE_MOVE_SEND_ONCE) {
            if (!(reply_e->type & MACH_PORT_TYPE_SEND_ONCE)) return MACH_SEND_INVALID_REPLY;
        } else if (local_disp == MACH_MSG_TYPE_MOVE_SEND || local_disp == MACH_MSG_TYPE_COPY_SEND) {
            if (!(reply_e->type & MACH_PORT_TYPE_SEND)) return MACH_SEND_INVALID_REPLY;
        } else {
            return MACH_SEND_INVALID_REPLY;
        }
    }

    /* If destination is dead or has no receiver, the message cannot be delivered.
     * Under Mach IPC semantics, any send-once right carried as the reply port
     * must produce a MACH_NOTIFY_SEND_ONCE (0x47) notification to the reply port.
     */
    if (dest_is_dead) {
        /* Consume moved destination right */
        if (dest_e) {
            if (remote_disp == MACH_MSG_TYPE_MOVE_SEND) {
                ipc_entry_drop_uref(dest_e);
                if (dest_e->urefs == 0) {
                    dest_e->type &= ~MACH_PORT_TYPE_SEND;
                    if (dest_p && dest_p->srights > 0) dest_p->srights--;
                    if (dest_e->type == MACH_PORT_TYPE_NONE) ipc_entry_free(dest_e);
                }
            } else if (remote_disp == MACH_MSG_TYPE_MOVE_SEND_ONCE) {
                dest_e->type &= ~MACH_PORT_TYPE_SEND_ONCE;
                if (dest_p && dest_p->sorights > 0) dest_p->sorights--;
                if (dest_e->type == MACH_PORT_TYPE_NONE) ipc_entry_free(dest_e);
            }
        }
        /* Deliver MACH_NOTIFY_SEND_ONCE to reply port if reply right was send-once */
        if (reply_name != MACH_PORT_NULL && reply_e && reply_e->port) {
            if (!reply_e->port->is_special_reply_port) reply_e->port->is_reply_port = 1;
            if (local_disp == MACH_MSG_TYPE_MOVE_SEND_ONCE) {
                struct ipc_port *rp = reply_e->port;
                reply_e->type &= ~MACH_PORT_TYPE_SEND_ONCE;
                if (reply_e->type == MACH_PORT_TYPE_NONE) ipc_entry_free(reply_e);
                ipc_send_once_notify_port_locked(rp);
                ipc_notify_all();
            } else if (local_disp == MACH_MSG_TYPE_MAKE_SEND_ONCE) {
                reply_e->port->sorights++;
                ipc_send_once_notify_port_locked(reply_e->port);
                ipc_notify_all();
            }
        }
        return MACH_SEND_INVALID_DEST;
    }

    /* Handle kobject ports */
    if (dest_p->kobject_kind == IPC_PORT_REMOTE) return relay_send_locked(dest_p, hdr, send_size);
    int trust_kr;
    if (intercept && g_trust_service && trust_bridge_intercept_locked(hdr, send_size, dest_p, &trust_kr))
        return trust_kr;
    if (dest_p->kobject_kind != PORT_KOBJECT_NONE) {
        /* A synchronous kobject reply is queued on the reply port's receive
         * right. A moved send-once right has its own name, freed below, so
         * the enqueue hook (EVFILT_MACHPORT) needs the receiving name. */
        mach_port_name_t reply_rcv_name = MACH_PORT_NULL;
        if (reply_e && reply_e->port)
            reply_rcv_name = (reply_e->type & MACH_PORT_TYPE_RECEIVE) ? reply_name
                                                                      : ipc_port_get_name_for_recv(reply_e->port);
        if (dest_p->kobject_kind == PORT_KOBJECT_LAUNCHD) {
            ipc_publish_cas_display_locked();
            uint8_t rep_buf[512];
            uint32_t rep_size = 0;
            int reply_enqueued = 0; /* M4: only fire the hook if a reply was actually enqueued */
            int kind = launchd_process_msg(hdr, send_size, rep_buf, sizeof(rep_buf), &rep_size);
            if (kind) {
                if (reply_name != MACH_PORT_NULL && reply_e && reply_e->port) {
                    struct ipc_kmsg *rep_kmsg = kmsg_alloc(rep_size);
                    if (rep_kmsg) {
                        for (uint32_t i = 0; i < rep_size; i++) rep_kmsg->data[i] = rep_buf[i];
                        rep_kmsg->size = rep_size;
                        rep_kmsg->reply_port = NULL;
                        /* M7: preserve the reply header's remote disposition
                         * (the receive-side rebuild re-derives msgh_bits from
                         * this), instead of forcing PORT_NULL. */
                        rep_kmsg->reply_type = (uint8_t)MACH_MSGH_BITS_REMOTE(((const mach_msg_header_t *)rep_buf)->msgh_bits);
                        rep_kmsg->is_complex = (((const mach_msg_header_t *)rep_buf)->msgh_bits & MACH_MSGH_BITS_COMPLEX) ? 1 : 0;
                        rep_kmsg->is_launchd = 1;

                        struct ipc_port *rp = reply_e->port;
                        if (kind >= LAUNCHD_CHECKIN_REPLY && kind < LAUNCHD_CHECKIN_REPLY + LAUNCHD_LISTENERS) {
                            unsigned index = (unsigned)(kind - LAUNCHD_CHECKIN_REPLY);
                            rep_kmsg->is_listener_checkin = 1;
                            rep_kmsg->listener_index = index;
                            launchd_listeners[index].pending = rep_kmsg;
                            ipc_desc_store_port((uint8_t *)launchd_listeners[index].reply_dest, rp);
                        }
                        if (!rp->is_special_reply_port) rp->is_reply_port = 1;
                        rp->seqno++;
                        rep_kmsg->seqno = rp->seqno;
                        if (rp->queue_tail) {
                            rp->queue_tail->next = rep_kmsg;
                            rp->queue_tail = rep_kmsg;
                        } else {
                            rp->queue_head = rep_kmsg;
                            rp->queue_tail = rep_kmsg;
                        }
                        rp->msgcount++;
                        reply_enqueued = 1;
                    }
                }
            }
            if (reply_e && (local_disp == MACH_MSG_TYPE_MOVE_SEND_ONCE)) {
                reply_e->type &= ~MACH_PORT_TYPE_SEND_ONCE;
                if (reply_e->type == MACH_PORT_TYPE_NONE) ipc_entry_free(reply_e);
            }
            if (remote_disp == MACH_MSG_TYPE_MOVE_SEND) {
                ipc_entry_drop_uref(dest_e);
                if (dest_e->urefs == 0) {
                    dest_e->type &= ~MACH_PORT_TYPE_SEND;
                    if (dest_e->type == MACH_PORT_TYPE_NONE) ipc_entry_free(dest_e);
                }
            } else if (remote_disp == MACH_MSG_TYPE_MOVE_SEND_ONCE) {
                dest_e->type &= ~MACH_PORT_TYPE_SEND_ONCE;
                if (dest_e->type == MACH_PORT_TYPE_NONE) ipc_entry_free(dest_e);
            }
            ipc_notify_all();
            /* M4: never fire the hook with rep_size == 0 (no reply enqueued). */
            if (reply_enqueued && rep_size > 0) ipc_enqueue_hook_deferred(reply_rcv_name, rep_size);
            return MACH_MSG_SUCCESS;
        }

        if (dest_p->kobject_kind == PORT_KOBJECT_BKS_DISPLAY ||
            dest_p->kobject_kind == PORT_KOBJECT_CAS_DISPLAY) {
            uint8_t rep_buf[256];
            uint32_t rep_size = 0;
            int reply_enqueued = 0; /* M4: only fire the hook if a reply was actually enqueued */
            int is_cas = dest_p->kobject_kind == PORT_KOBJECT_CAS_DISPLAY;
            int handled = is_cas
                ? cas_display_process_msg(hdr, send_size, rep_buf, sizeof(rep_buf), &rep_size)
                : bks_display_process_msg(hdr, send_size, rep_buf, sizeof(rep_buf), &rep_size);
            if (handled && reply_e && reply_e->port) {
                struct ipc_kmsg *rep_kmsg = kmsg_alloc(rep_size);
                if (!rep_kmsg) return MACH_SEND_NO_BUFFER;
                memcpy(rep_kmsg->data, rep_buf, rep_size);
                const mach_msg_header_t *rep = (const mach_msg_header_t *)rep_kmsg->data;
                rep_kmsg->reply_type = (uint8_t)MACH_MSGH_BITS_REMOTE(rep->msgh_bits);
                rep_kmsg->is_complex = (rep->msgh_bits & MACH_MSGH_BITS_COMPLEX) != 0;
                rep_kmsg->is_cas_reply = is_cas;
                struct ipc_port *rp = reply_e->port;
                if (!rp->is_special_reply_port) rp->is_reply_port = 1;
                rep_kmsg->seqno = ++rp->seqno;
                if (rp->queue_tail) rp->queue_tail->next = rep_kmsg;
                else rp->queue_head = rep_kmsg;
                rp->queue_tail = rep_kmsg;
                rp->msgcount++;
                reply_enqueued = 1;
            }
            if (reply_e && (local_disp == MACH_MSG_TYPE_MOVE_SEND_ONCE)) {
                reply_e->type &= ~MACH_PORT_TYPE_SEND_ONCE;
                if (reply_e->type == MACH_PORT_TYPE_NONE) ipc_entry_free(reply_e);
            }
            if (remote_disp == MACH_MSG_TYPE_MOVE_SEND) {
                ipc_entry_drop_uref(dest_e);
                if (dest_e->urefs == 0) {
                    dest_e->type &= ~MACH_PORT_TYPE_SEND;
                    if (dest_e->type == MACH_PORT_TYPE_NONE) ipc_entry_free(dest_e);
                }
            } else if (remote_disp == MACH_MSG_TYPE_MOVE_SEND_ONCE) {
                dest_e->type &= ~MACH_PORT_TYPE_SEND_ONCE;
                if (dest_e->type == MACH_PORT_TYPE_NONE) ipc_entry_free(dest_e);
            }
            ipc_notify_all();
            /* M4: never fire the hook with rep_size == 0 (no reply enqueued). */
            if (reply_enqueued && rep_size > 0) ipc_enqueue_hook_deferred(reply_rcv_name, rep_size);
            return MACH_MSG_SUCCESS;
        }

        if (dest_p->kobject_kind == PORT_KOBJECT_SVCHOST ||
            dest_p->kobject_kind == PORT_KOBJECT_IOKIT ||
            dest_p->kobject_kind == PORT_KOBJECT_HIDSYS) {
            static uint8_t scratch_reply[8192]; /* shared only under ipc_lock */
            uint8_t *rep_buf = scratch_reply;
            uint32_t svc_cap = SVCHOST_MAX_REPLY;
            struct ipc_kmsg *secitem_reply = NULL;
            uint32_t rep_size = 0;
            int reply_enqueued = 0; /* M4: only fire the hook if a reply was actually enqueued */
            mach_msg_header_t *mh = (mach_msg_header_t *)hdr;
            mach_port_name_t saved_remote = mh->msgh_remote_port;
            /* libxpc connection ports (iOS 17+): the first message to a mach service is "w00t"
             * (0x77303074) carrying MOVE_RECEIVE of the client's connection port + MOVE_SEND of its
             * reply endpoint. All later messages go to the connection port, so it becomes a SVCHOST
             * kobject aliasing the service port (dispatch below rewrites the remote name). */
            if (dest_p->kobject_kind == PORT_KOBJECT_SVCHOST && hdr->msgh_id == 0x77303074 &&
                (hdr->msgh_bits & MACH_MSGH_BITS_COMPLEX) && send_size >= 52 &&
                *(const uint32_t *)((const uint8_t *)hdr + 24) >= 1 &&
                ((const uint8_t *)hdr)[24 + 4 + 10] == MACH_MSG_TYPE_MOVE_RECEIVE) {
                mach_port_name_t cname = *(const uint32_t *)((const uint8_t *)hdr + 28);
                struct ipc_entry *ce = ipc_entry_lookup(cname);
                if (ce && ce->port && (ce->type & MACH_PORT_TYPE_RECEIVE)) {
                    ce->port->kobject_kind = PORT_KOBJECT_SVCHOST;
                    ce->port->svc_alias = dest_p->svc_alias ? dest_p->svc_alias : saved_remote;
                    if (g_ipc_trace) {
                        ipc_print_str("[ipc] w00t: connection port 0x"); ipc_print_hex(cname);
                        ipc_print_str(" -> service 0x"); ipc_print_hex(ce->port->svc_alias); ipc_print_str("\n");
                    }
                    if (g_ipc_trace) { ipc_print_str("[ipc] w00t: ndesc="); ipc_print_uint(*(const uint32_t *)((const uint8_t *)hdr + 24));
                        ipc_print_str(" size="); ipc_print_uint(send_size); ipc_print_str(" local=0x"); ipc_print_hex(hdr->msgh_local_port); ipc_print_str("\n"); }
                    if (*(const uint32_t *)((const uint8_t *)hdr + 24) >= 2 && send_size >= 52) {
                        extern void fakeboard_note_w00t(uint32_t service_port, uint32_t endpoint);
                        mach_port_name_t ep = *(const uint32_t *)((const uint8_t *)hdr + 40);
                        if (g_ipc_trace) { ipc_print_str("[ipc] w00t: endpoint 0x"); ipc_print_hex(ep); ipc_print_str("\n"); }
                        fakeboard_note_w00t(ce->port->svc_alias, ep);
                    }
                }
            }
            /* w00t carries no XPC payload and gets no reply on XNU: consume it here. */
            int is_w00t = (dest_p->kobject_kind == PORT_KOBJECT_SVCHOST && hdr->msgh_id == 0x77303074);
            mach_port_name_t service = dest_p->svc_alias ? dest_p->svc_alias : saved_remote;
            if (!is_w00t && dest_p->kobject_kind == PORT_KOBJECT_SVCHOST
#ifdef __linux__
                && svchost_lookup_port
#endif
                ) {
                uint32_t reserve_cap = 0;
                if (service == svchost_lookup_port(SECITEM_SERVICE_NAME)) {
                    reserve_cap = SECITEM_INLINE_REPLY_MAX;
                } else if (service == svchost_lookup_port(CFPREFSD_AGENT_SERVICE) ||
                           service == svchost_lookup_port(CFPREFSD_DAEMON_SERVICE)) {
                    reserve_cap = CFPREFSD_INLINE_REPLY_MAX;
                }
                if (reserve_cap) {
                    /* Reserve queue storage *before* a mutating handler
                     * commits. A failed send leaves the request/rights intact. */
                    svc_cap = reserve_cap;
                    secitem_reply = kmsg_alloc(svc_cap);
                    if (!secitem_reply) return MACH_SEND_NO_BUFFER;
                    rep_buf = secitem_reply->data;
                }
            }
            mh->msgh_remote_port = service;
            struct ipc_event_reply event_reply = {0};
            if (dest_p->kobject_kind == PORT_KOBJECT_IOKIT) g_event_reply = &event_reply;
            int handled = is_w00t ? 0
                : (dest_p->kobject_kind == PORT_KOBJECT_IOKIT)
                    ? iokit_process_msg(hdr, send_size, rep_buf, sizeof(scratch_reply), &rep_size)
                : (dest_p->kobject_kind == PORT_KOBJECT_HIDSYS)
                    ? hidsys_process_msg(hdr, send_size, rep_buf, sizeof(scratch_reply), &rep_size)
                    : svchost_process_msg(hdr, send_size, rep_buf, svc_cap, &rep_size);
            g_event_reply = NULL;
            mh->msgh_remote_port = saved_remote;
            if (dest_p->kobject_kind == PORT_KOBJECT_SVCHOST) g_svc_pump_pending = 1;
            if (handled && rep_size > 0) {
                /* IOKit builds its single port descriptor with a namespace
                 * name. Convert it once here; direct MIG fixtures see the
                 * same name. Only a new client transfers a construction uref. */
                mach_port_name_t io_name = MACH_PORT_NULL;
                if (dest_p->kobject_kind == PORT_KOBJECT_IOKIT && rep_size >= 40 &&
                    (((mach_msg_header_t *)rep_buf)->msgh_bits & MACH_MSGH_BITS_COMPLEX) &&
                    rep_buf[39] == MACH_MSG_PORT_DESCRIPTOR) {
                    memcpy(&io_name, rep_buf + 28, sizeof(io_name));
                    ipc_desc_store_port(rep_buf + 28, ipc_port_from_name(io_name));
                }
                if (reply_name != MACH_PORT_NULL && reply_e && reply_e->port) {
                    struct ipc_kmsg *rep_kmsg = secitem_reply ? secitem_reply : event_reply.message;
                    if (!rep_kmsg) rep_kmsg = kmsg_alloc(rep_size);
                    if (rep_kmsg) {
                        event_reply.message = NULL;
                        if (!secitem_reply) memcpy(rep_kmsg->data, rep_buf, rep_size);
                        secitem_reply = NULL; /* queue now owns the reservation */
                        if (event_reply.event) {
                            /* Transfer the construction uref into the message. On
                             * receive, the scalar is translated to the receiving name. */
                            struct ipc_port *p = ipc_port_from_name(event_reply.event);
                            ++p->iokit_refs;
                            ipc_desc_store_port(rep_kmsg->data + 44, p);
                            rep_kmsg->is_iokit_event_create = 1;
                        }
                        if (io_name) ipc_iokit_hold_desc(rep_kmsg, rep_kmsg->data + 28,
                                                         ipc_port_from_name(io_name));
                        rep_kmsg->size = rep_size;
                        rep_kmsg->reply_port = NULL;
                        /* M7: preserve the reply header's remote disposition
                         * (the receive-side rebuild re-derives msgh_bits from
                         * this), instead of forcing PORT_NULL. */
                        rep_kmsg->reply_type = (uint8_t)MACH_MSGH_BITS_REMOTE(((const mach_msg_header_t *)rep_buf)->msgh_bits);
                        rep_kmsg->is_complex = (((const mach_msg_header_t *)rep_buf)->msgh_bits & MACH_MSGH_BITS_COMPLEX) ? 1 : 0;
                        if (dest_p->kobject_kind == PORT_KOBJECT_SVCHOST &&
                            rep_size == sizeof(mach_msg_header_t) &&
                            !rep_kmsg->is_complex &&
                            ((const mach_msg_header_t *)rep_buf)->msgh_id == MACH_NOTIFY_SEND_ONCE) {
                            /* Deliver true kernel trailer (PID 0, token {0,1}) so
                             * Foundation's NSXPCConnection treats it as a send-once
                             * death notification instead of feeding it to NSXPCDecoder. */
                            rep_kmsg->is_kernel_notification = 1;
                        } else {
                            rep_kmsg->is_launchd = 1;
                        }

                        struct ipc_port *rp = reply_e->port;
                        if (!rp->is_special_reply_port) rp->is_reply_port = 1;
                        rp->seqno++;
                        rep_kmsg->seqno = rp->seqno;
                        if (rp->queue_tail) {
                            rp->queue_tail->next = rep_kmsg;
                            rp->queue_tail = rep_kmsg;
                        } else {
                            rp->queue_head = rep_kmsg;
                            rp->queue_tail = rep_kmsg;
                        }
                        rp->msgcount++;
                        reply_enqueued = 1;
                    }
                }
                if (io_name) ipc_iokit_drop_client_send_locked(io_name);
                if (event_reply.event) ipc_iokit_drop_client_send_locked(event_reply.event);
                if (event_reply.message) kmsg_free(event_reply.message);
                if (!reply_enqueued && reply_name && dest_p->kobject_kind == PORT_KOBJECT_IOKIT)
                    return MACH_SEND_NO_BUFFER;
            }
            if (secitem_reply) kmsg_free(secitem_reply); /* one-way / no reply */
            if (reply_e && (local_disp == MACH_MSG_TYPE_MOVE_SEND_ONCE)) {
                reply_e->type &= ~MACH_PORT_TYPE_SEND_ONCE;
                if (reply_e->type == MACH_PORT_TYPE_NONE) ipc_entry_free(reply_e);
            }
            if (remote_disp == MACH_MSG_TYPE_MOVE_SEND) {
                ipc_entry_drop_uref(dest_e);
                if (dest_e->urefs == 0) {
                    dest_e->type &= ~MACH_PORT_TYPE_SEND;
                    if (dest_e->type == MACH_PORT_TYPE_NONE) ipc_entry_free(dest_e);
                }
            } else if (remote_disp == MACH_MSG_TYPE_MOVE_SEND_ONCE) {
                dest_e->type &= ~MACH_PORT_TYPE_SEND_ONCE;
                if (dest_e->type == MACH_PORT_TYPE_NONE) ipc_entry_free(dest_e);
            }
            ipc_notify_all();
            /* M4: never fire the hook with rep_size == 0 (no reply enqueued). */
            if (reply_enqueued && rep_size > 0) ipc_enqueue_hook_deferred(reply_rcv_name, rep_size);
            return MACH_MSG_SUCCESS;
        }

        if (dest_p->kobject_kind == PORT_KOBJECT_NOTIFYD) {
            /* notifyd (task 009, S2). The request is copied to a
             * stack buffer and a 52-byte audit trailer is appended
             * (is_launchd 0, so the trailer carries the server's
             * own pid, matching checkin's server_pid). The copy
             * is needed because notifyd reads the audit token from
             * the trailer, and kobject dispatch runs at send time,
             * before any trailer exists. The largest legitimate
             * request (regenerate with a 512-byte name and a
             * 1024-byte path) is about 1.7 KB, so a 2048-byte
             * buffer covers it; a bigger message falls back to
             * the untrailered call and gets MIG_BAD_ARGUMENTS.
             * Request descriptors still hold names here (the
             * branch runs before the send-path translation), so
             * notifyd validates ports by name. */
            uint8_t rep_buf[NOTIFYD_MAX_REPLY];
            uint8_t req_copy[2048];
            uint32_t rep_size = 0;
            const mach_msg_header_t *req_hdr = hdr;
            uint32_t req_size = send_size;
            /* The size is the mach_msg send_size, as in XNU: 23G90
             * libsystem_notify MIG stubs leave msgh_size 0, which
             * put the trailer over the header (seen as id=501, the
             * audit auid). */
            uint32_t msz = send_size & ~3u;
            if (msz >= sizeof(mach_msg_header_t) && msz + 52 <= sizeof(req_copy)) {
                uint32_t toff = msz;
                uint32_t i;
                for (i = 0; i < msz; i++)
                    req_copy[i] = ((const uint8_t *)hdr)[i];
                ((mach_msg_header_t *)req_copy)->msgh_size = msz;
                ipc_fill_trailer(req_copy + toff, 52, dest_p->seqno, dest_p, 0, 0);
                req_hdr = (const mach_msg_header_t *)req_copy;
                req_size = toff + 52;
            }
            if (notifyd_process_msg(req_hdr, req_size, rep_buf,
                                    sizeof(rep_buf), &rep_size)) {
                if (rep_size > 0 && reply_name != MACH_PORT_NULL &&
                    reply_e && reply_e->port) {
                    struct ipc_kmsg *rep_kmsg = kmsg_alloc(rep_size);
                    if (rep_kmsg) {
                        uint32_t i;
                        for (i = 0; i < rep_size; i++)
                            rep_kmsg->data[i] = rep_buf[i];
                        rep_kmsg->size = rep_size;
                        rep_kmsg->reply_port = NULL;
                        rep_kmsg->reply_type = 0;
                        rep_kmsg->is_complex = (((const mach_msg_header_t *)rep_buf)->msgh_bits & MACH_MSGH_BITS_COMPLEX) ? 1 : 0;
                        /* is_launchd 0: the reply trailer carries
                         * the server's own pid, not forged pid 1. */
                        rep_kmsg->is_launchd = 0;
                        if (rep_kmsg->is_complex) {
                            /* Translate port descriptors in the
                             * reply (name -> carried port pointer,
                             * with the send-path disposition
                             * semantics), so the receive path can
                             * copy the right out to the client.
                             * Only move_receive occurs in notifyd
                             * replies (generate_common_port and
                             * register_mach_port_3). */
                            mach_msg_body_t *rbody = (mach_msg_body_t *)(rep_kmsg->data + sizeof(mach_msg_header_t));
                            uint32_t rcount = rbody->msgh_descriptor_count;
                            uint8_t *rdesc = (uint8_t *)(rbody + 1);
                            /* 067 lane 09: the count comes from our own
                             * reply, so this guard never fires on good
                             * traffic; it keeps a bad count from walking
                             * rdesc off the end of the reply buffer and
                             * writing a port pointer past it. */
                            const uint8_t *rmsg_end = rep_kmsg->data + rep_size;
                            uint32_t ri;
                            for (ri = 0; ri < rcount; ri++) {
                                if (!ipc_desc_fits(rdesc, rmsg_end, 12)) break;
                                uint8_t rtype = rdesc[11];
                                if (rtype == MACH_MSG_PORT_DESCRIPTOR) {
                                    mach_port_name_t rname = *(mach_port_name_t *)rdesc;
                                    uint8_t rdisp = rdesc[10];
                                    struct ipc_entry *re = ipc_entry_lookup(rname);
                                    struct ipc_port *rport = ipc_copyin_right(re, rdisp, reply_e->port);
                                    ipc_desc_store_port(rdesc, rport);
                                    rdesc += 12;
                                    rep_kmsg->owned_desc_end = (uint32_t)(rdesc - rep_kmsg->data);
                                } else if (rtype == MACH_MSG_OOL_DESCRIPTOR || rtype == MACH_MSG_OOL_VOLATILE_DESCRIPTOR) {
                                    rdesc += 16;
                                } else if (rtype == MACH_MSG_OOL_PORTS_DESCRIPTOR) {
                                    rdesc += 24;
                                } else {
                                    rdesc += 12;
                                }
                            }
                        }
                        struct ipc_port *rp = reply_e->port;
                        if (!rp->is_special_reply_port) rp->is_reply_port = 1;
                        rp->seqno++;
                        rep_kmsg->seqno = rp->seqno;
                        if (rp->queue_tail) {
                            rp->queue_tail->next = rep_kmsg;
                            rp->queue_tail = rep_kmsg;
                        } else {
                            rp->queue_head = rep_kmsg;
                            rp->queue_tail = rep_kmsg;
                        }
                        rp->msgcount++;
                        /* The moved send-once alias can be freed below. Queue the
                         * receive name while the reply port is still locked. */
                        mach_port_name_t recv_name = (reply_e->type & MACH_PORT_TYPE_RECEIVE)
                            ? reply_name : ipc_port_get_name_for_recv(rp);
                        ipc_enqueue_hook_deferred(recv_name, rep_size);
                    }
                }
            }
            if (reply_e && (local_disp == MACH_MSG_TYPE_MOVE_SEND_ONCE)) {
                reply_e->type &= ~MACH_PORT_TYPE_SEND_ONCE;
                if (reply_e->type == MACH_PORT_TYPE_NONE) ipc_entry_free(reply_e);
            }
            if (remote_disp == MACH_MSG_TYPE_MOVE_SEND) {
                ipc_entry_drop_uref(dest_e);
                if (dest_e->urefs == 0) {
                    dest_e->type &= ~MACH_PORT_TYPE_SEND;
                    if (dest_e->type == MACH_PORT_TYPE_NONE) ipc_entry_free(dest_e);
                }
            } else if (remote_disp == MACH_MSG_TYPE_MOVE_SEND_ONCE) {
                dest_e->type &= ~MACH_PORT_TYPE_SEND_ONCE;
                if (dest_e->type == MACH_PORT_TYPE_NONE) ipc_entry_free(dest_e);
            }
            ipc_notify_all();
            return MACH_MSG_SUCCESS;
        }

        ipc_log_kobject_id(hdr->msgh_id);
        if (reply_name != MACH_PORT_NULL && reply_e && reply_e->port) {
            struct ipc_kmsg *rep_kmsg = kmsg_alloc(sizeof(mig_reply_error_t));
            if (rep_kmsg) {
                mig_reply_error_t *rep = (mig_reply_error_t *)rep_kmsg->data;
                rep->Head.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_PORT_SEND_ONCE, 0);
                rep->Head.msgh_size = sizeof(mig_reply_error_t);
                rep->Head.msgh_remote_port = reply_name;
                rep->Head.msgh_local_port = MACH_PORT_NULL;
                rep->Head.msgh_voucher_port = MACH_PORT_NULL;
                rep->Head.msgh_id = hdr->msgh_id + 100;
                rep->NDR.mig_vers = 0;
                rep->NDR.if_vers = 0;
                rep->NDR.reserved1 = 0;
                rep->NDR.mig_encoding = 0;
                rep->NDR.int_rep = 1;
                rep->NDR.char_rep = 0;
                rep->NDR.float_rep = 0;
                rep->NDR.reserved2 = 0;
                rep->RetCode = -301; /* MIG_BAD_ID */
                /* M7: the reply header's remote disposition is PORT_SEND_ONCE;
                 * carry it so the receive-side rebuild preserves it. */
                rep_kmsg->reply_type = MACH_MSG_TYPE_PORT_SEND_ONCE;

                struct ipc_port *rp = reply_e->port;
                if (rp->queue_tail) {
                    rp->queue_tail->next = rep_kmsg;
                    rp->queue_tail = rep_kmsg;
                } else {
                    rp->queue_head = rep_kmsg;
                    rp->queue_tail = rep_kmsg;
                }
                rp->msgcount++;
                /* MIG_BAD_ID reply hook: the reply port has a new message. */
                ipc_enqueue_hook_deferred(reply_rcv_name, sizeof(mig_reply_error_t));
            }
        }
        /* The reply consumed a moved send-once right, as in the other
         * kobject branches. */
        if (reply_e && local_disp == MACH_MSG_TYPE_MOVE_SEND_ONCE) {
            reply_e->type &= ~MACH_PORT_TYPE_SEND_ONCE;
            if (reply_e->type == MACH_PORT_TYPE_NONE) ipc_entry_free(reply_e);
        }
        /* Consume destination right if moved */
        if (remote_disp == MACH_MSG_TYPE_MOVE_SEND) {
            ipc_entry_drop_uref(dest_e);
            if (dest_e->urefs == 0) {
                dest_e->type &= ~MACH_PORT_TYPE_SEND;
                if (dest_e->type == MACH_PORT_TYPE_NONE) ipc_entry_free(dest_e);
            }
        } else if (remote_disp == MACH_MSG_TYPE_MOVE_SEND_ONCE) {
            dest_e->type &= ~MACH_PORT_TYPE_SEND_ONCE;
            if (dest_e->type == MACH_PORT_TYPE_NONE) ipc_entry_free(dest_e);
        }
        ipc_notify_all();
        return MACH_MSG_SUCCESS;
    }

    /* Allocate kmsg */
    struct ipc_kmsg *kmsg = kmsg_alloc(send_size);
    if (!kmsg) return MACH_SEND_NO_BUFFER;

    uint8_t *src_bytes = (uint8_t *)hdr;
    for (uint32_t i = 0; i < send_size; i++) {
        kmsg->data[i] = src_bytes[i];
    }
    mach_msg_header_t *khdr = (mach_msg_header_t *)kmsg->data;
    khdr->msgh_size = send_size;

    int circular = 0;
    int desc_status = ipc_msg_desc_check(khdr, send_size, 1);
    if (!desc_status) desc_status = ipc_validate_transfer(khdr, dest_p, &circular);
    kmsg->is_complex = (khdr->msgh_bits & MACH_MSGH_BITS_COMPLEX) != 0;
    if (!desc_status && kmsg->is_complex) desc_status = ipc_prepare_ool(kmsg);
    if (desc_status) { kmsg_free(kmsg); return desc_status; }

    /* Each queued request owns its destination send right. In particular, a
     * NO_SENDERS request on a different notification port must not overtake
     * the last w00t while that w00t is still on the listener's queue. */
    if (ipc_delivered_type(remote_disp) == MACH_MSG_TYPE_PORT_SEND) {
        ipc_desc_store_port((uint8_t *)kmsg->send_destination, ipc_copyin_right(dest_e, remote_disp, dest_p));
    } else if (remote_disp == MACH_MSG_TYPE_MOVE_SEND_ONCE) {
        dest_e->type &= ~MACH_PORT_TYPE_SEND_ONCE;
        dest_p->sorights--;
        if (!dest_e->type) ipc_entry_free(dest_e);
    }

    /* In-flight reply port */
    if (reply_name != MACH_PORT_NULL && reply_e) {
        struct ipc_port *rp = ipc_copyin_right(reply_e, local_disp, dest_p);
        kmsg->reply_port = rp;
        kmsg->reply_gen = rp->gen;
        kmsg->reply_type = ipc_delivered_type(local_disp);
        if (!rp->is_special_reply_port) rp->is_reply_port = 1;
    }

    if (kmsg->is_complex) {
        mach_msg_body_t *body = (mach_msg_body_t *)(kmsg->data + sizeof(mach_msg_header_t));
        uint32_t count = body->msgh_descriptor_count;
        uint8_t *desc_ptr = (uint8_t *)(body + 1);
        for (uint32_t i = 0; i < count; i++) {
            uint8_t type = desc_ptr[11];
            if (type == MACH_MSG_PORT_DESCRIPTOR || type == MACH_MSG_GUARDED_PORT_DESCRIPTOR) {
                mach_port_t port_name = *(mach_port_t *)desc_ptr;
                struct ipc_entry *pe = ipc_entry_lookup(port_name);
                ipc_desc_store_port(desc_ptr, ipc_copyin_right(pe, desc_ptr[10], dest_p));
            } else if ((type == MACH_MSG_OOL_DESCRIPTOR || type == MACH_MSG_OOL_VOLATILE_DESCRIPTOR) && desc_ptr[8]) {
                uint64_t source;
                memcpy(&source, src_bytes + (desc_ptr - kmsg->data), sizeof(source));
                if (source) mach_vm_deallocate(0x103, source, *(uint32_t *)(desc_ptr + 12));
            }
            desc_ptr += ipc_descriptor_size(type);
        }
        kmsg->owned_desc_end = (uint32_t)(desc_ptr - kmsg->data);
    }

    if (circular) {
        kmsg_free(kmsg); /* its own receive right would be unreachable */
    } else {
        struct ipc_entry *entry = ipc_entry_lookup(dest_name);
        mach_port_name_t receiver = entry && entry->port == dest_p && (entry->type & MACH_PORT_TYPE_RECEIVE)
                                  ? dest_name : ipc_port_get_name_for_recv(dest_p);
        ipc_enqueue_locked(dest_p, kmsg, receiver);
    }

    if (g_ipc_trace) {
        ipc_print_str("[ipc] send id=");
        ipc_print_uint(hdr->msgh_id);
        ipc_print_str(" dest=0x");
        ipc_print_hex(dest_name);
        ipc_print_str(" size=");
        ipc_print_uint(send_size);
        ipc_print_str("\n");
    }

    return MACH_MSG_SUCCESS;
}

/* Rotate among ready members. Always scanning from entry 1 lets a busy
 * dispatch port indefinitely hide an already queued run-loop timer. Peek
 * uses the same order, but only removing a message advances the cursor. */
static uint32_t ipc_pset_ready_member_locked(struct ipc_entry *set, mach_port_name_t name) {
    uint32_t peak = g_entry_peak;
    uint32_t i = set->pset_last_member;
    if (i > peak) i = 0;
    for (uint32_t n = 0; n < peak; n++) {
        if (++i > peak) i = 1;
        struct ipc_entry *e = &g_entries[i];
        if (e->in_use && (e->type & MACH_PORT_TYPE_RECEIVE) && e->port &&
            e->port->queue_head && ipc_port_in_pset(e->port, name)) return i;
    }
    return 0;
}

/* Wake diagnostics (w32, off unless rn_trace enables them under
 * IOSWINE_RN_TRACE=1). CFRunLoopWakeUp sends a 24-byte, id 0 message with
 * no reply port and MACH_SEND_TIMEOUT to rl->_wakeUpPort. Each such send
 * logs the destination's port sets and the threads currently inside a
 * receive on the port or on one of those sets, so one live run shows
 * whether a wakeup reaches the set its run loop sleeps on. */
static int g_ipc_wake_trace;
static uint32_t g_ipc_wake_lines;
#define IPC_WAKE_TRACE_MAX_LINES 4000
#define IPC_WAKE_WAITERS 64
static struct {
    int32_t tid;
    mach_port_name_t name;
} g_ipc_wake_waiters[IPC_WAKE_WAITERS]; /* ipc_lock */

void ipc_set_wake_trace(int on) {
    __atomic_store_n(&g_ipc_wake_trace, on, __ATOMIC_RELEASE);
}

static int32_t ipc_wake_tid(void) {
#ifdef SYS_gettid
    return (int32_t)sys0(SYS_gettid);
#else
    return 0; /* host-shim linux.h has no gettid */
#endif
}

static int ipc_wake_waiter_add_locked(mach_port_name_t name) {
    for (int i = 0; i < IPC_WAKE_WAITERS; i++) {
        if (g_ipc_wake_waiters[i].name) continue;
        g_ipc_wake_waiters[i].tid = ipc_wake_tid();
        g_ipc_wake_waiters[i].name = name;
        return i;
    }
    return -1;
}

static void ipc_wake_waiter_del_locked(int slot) {
    if (slot >= 0 && slot < IPC_WAKE_WAITERS) g_ipc_wake_waiters[slot].name = 0;
}

static int ipc_wake_trace_budget(void) {
    return __atomic_add_fetch(&g_ipc_wake_lines, 1, __ATOMIC_RELAXED) <= IPC_WAKE_TRACE_MAX_LINES;
}

static void ipc_wake_trace_send_locked(mach_port_name_t dest, int kr) {
    if (!ipc_wake_trace_budget()) return;
    struct ipc_entry *e = ipc_entry_lookup(dest);
    struct ipc_port *p = e ? e->port : NULL;
    ipc_print_str("[ipc-wake] send tid=");
    ipc_print_uint((uint32_t)ipc_wake_tid());
    ipc_print_str(" dest=0x");
    ipc_print_hex(dest);
    ipc_print_str(" kr=0x");
    ipc_print_hex((uint32_t)kr);
    if (!p) {
        ipc_print_str(" (no port)\n");
        return;
    }
    ipc_print_str(" recv=");
    ipc_print_uint(p->has_receive_right);
    ipc_print_str(" q=");
    ipc_print_uint(p->msgcount);
    ipc_print_str(" sets=");
    uint32_t n = p->pset_count;
    for (uint32_t i = 0; i < n && i < IPC_PORT_MAX_PSETS; i++) {
        if (i) ipc_print_str(",");
        ipc_print_str("0x");
        ipc_print_hex(p->pset_names[i]);
    }
    if (!n) ipc_print_str("none");
    ipc_print_str(" waiters=");
    int any = 0;
    for (int i = 0; i < IPC_WAKE_WAITERS; i++) {
        mach_port_name_t w = g_ipc_wake_waiters[i].name;
        if (!w || (w != dest && !ipc_port_in_pset(p, w))) continue;
        if (any++) ipc_print_str(",");
        ipc_print_uint((uint32_t)g_ipc_wake_waiters[i].tid);
        ipc_print_str("@0x");
        ipc_print_hex(w);
    }
    if (!any) ipc_print_str("NONE");
    ipc_print_str("\n");
}

static void ipc_wake_trace_rcv(mach_port_name_t rcv_name, const mach_msg_header_t *h) {
    if (!ipc_wake_trace_budget()) return;
    ipc_print_str("[ipc-wake] rcv tid=");
    ipc_print_uint((uint32_t)ipc_wake_tid());
    ipc_print_str(" on=0x");
    ipc_print_hex(rcv_name);
    ipc_print_str(" live=0x");
    ipc_print_hex(h->msgh_local_port);
    ipc_print_str("\n");
}

uint32_t ipc_port_peek_size(mach_port_name_t name) {
    if (!g_ipc_inited) ipc_init();
    ipc_lock();
    struct ipc_entry *e = ipc_entry_lookup(name);
    uint32_t sz = 0;
    if (e && (e->type & MACH_PORT_TYPE_RECEIVE) && e->port && e->port->queue_head) {
        sz = e->port->queue_head->size;
    } else if (e && (e->type & MACH_PORT_TYPE_PORT_SET)) {
        uint32_t i = ipc_pset_ready_member_locked(e, name);
        if (i) sz = g_entries[i].port->queue_head->size;
    }
    /* Raw unlock (no hook drain): kevent_apply_changes calls this while
     * holding kq_lock, and draining would take kq_lock again. */
    ipc_unlock_raw();
    return sz;
}

static int ipc_rcv_locked(void *msg, uint64_t option, uint32_t rcv_size, mach_port_name_t rcv_name, uint32_t timeout) {
    struct ipc_entry *rcv_entry = ipc_entry_lookup(rcv_name);
    if (!rcv_entry || !(rcv_entry->type & (MACH_PORT_TYPE_RECEIVE | MACH_PORT_TYPE_PORT_SET))) {
        return MACH_RCV_INVALID_NAME;
    }

    struct mach_timebase_info tb;
    mach_timebase_info(&tb);
    uint64_t start_time = mach_absolute_time();
    uint64_t caller_deadline = 0;
    if (option & MACH_RCV_TIMEOUT) {
        uint64_t timeout_ns = (uint64_t)timeout * 1000000ULL;
        uint64_t timeout_ticks = (timeout_ns * tb.denom) / tb.numer;
        caller_deadline = start_time + timeout_ticks;
    }

    while (1) {
        struct ipc_entry *cur_entry = ipc_entry_lookup(rcv_name);
        if (!cur_entry || !(cur_entry->type & (MACH_PORT_TYPE_RECEIVE | MACH_PORT_TYPE_PORT_SET))) {
            return MACH_RCV_PORT_DIED;
        }
        rcv_entry = cur_entry;

        uint64_t now = mach_absolute_time();
        ipc_check_timers_locked(rcv_entry, rcv_name, now);

        struct ipc_port *recv_port = NULL;
        struct ipc_kmsg *kmsg = NULL;
        mach_port_name_t member_name = 0;
        uint32_t member_index = 0;

        if (rcv_entry->type & MACH_PORT_TYPE_RECEIVE) {
            recv_port = rcv_entry->port;
            if (!recv_port || !recv_port->has_receive_right) {
                return MACH_RCV_PORT_DIED;
            }
            kmsg = recv_port->queue_head;
            member_name = rcv_name;
        } else {
            member_index = ipc_pset_ready_member_locked(rcv_entry, rcv_name);
            if (member_index) {
                struct ipc_entry *member = &g_entries[member_index];
                recv_port = member->port;
                kmsg = recv_port->queue_head;
                member_name = (member_index << 8) | member->generation;
            }
        }

        if (kmsg) {
            uint32_t trailer_size = ipc_get_trailer_size(option);
            /* 067 lane 09: the trailer is written at the 4-aligned
             * offset ((kmsg->size + 3) & ~3), so the buffer must hold
             * the aligned size plus the trailer, not the raw size
             * plus the trailer. With a non-4-aligned message and an
             * exactly-fitting buffer the old code wrote up to 3 bytes
             * past the receiver's buffer. */
            uint32_t needed_size = ((kmsg->size + 3) & ~3) + trailer_size;

            if (rcv_size < needed_size) {
                if (msg) ((mach_msg_header_t *)msg)->msgh_size = needed_size;
                /* 23G90 libdispatch retries a knote's TOO_LARGE event with
                 * LARGE_IDENTITY but without MACH_RCV_LARGE, sized from the
                 * event. On XNU the kernel already received inside the
                 * knote, so that size is exact; here the head can be newer
                 * (port-set knotes, late enqueue hooks). Keep the message so
                 * the re-armed knote reports it, instead of destroying it. */
                if (option & (MACH_RCV_LARGE | MACH_RCV_LARGE_IDENTITY)) {
                    if (msg && (option & MACH_RCV_LARGE_IDENTITY))
                        ((mach_msg_header_t *)msg)->msgh_local_port = member_name;
                    return MACH_RCV_TOO_LARGE;
                } else {
                    /* Dequeue and destroy message */
                    if (member_index) rcv_entry->pset_last_member = member_index;
                    recv_port->queue_head = kmsg->next;
                    if (!recv_port->queue_head) recv_port->queue_tail = NULL;
                    recv_port->msgcount--;
                    if (recv_port->relay_exports) relay_queue_space_locked(recv_port);
                    kmsg_free(kmsg);
                    return MACH_RCV_TOO_LARGE;
                }
            }

            /* Dequeue message */
            if (member_index) rcv_entry->pset_last_member = member_index;
            recv_port->queue_head = kmsg->next;
            if (!recv_port->queue_head) recv_port->queue_tail = NULL;
            recv_port->msgcount--;
            if (recv_port->relay_exports) relay_queue_space_locked(recv_port);

            /* 067 lane 09: validate the queued message's descriptor
             * table before copying it out. Every message in the queue
             * passed the send-side pre-pass, and our own replies are
             * built by our code, so this never fires on good traffic;
             * it keeps a corrupt queued message from being delivered
             * with a half-rewritten descriptor table. */
            if (ipc_msg_desc_check((const mach_msg_header_t *)kmsg->data, kmsg->size, 0)) {
                kmsg_free(kmsg);
                return MACH_RCV_INVALID_TYPE;
            }

            /* Copy body to msg */
            if (kmsg->is_listener_checkin) {
                struct launchd_listener *listener = &launchd_listeners[kmsg->listener_index];
                if (kmsg != listener->pending || recv_port != ipc_desc_load_port((const uint8_t *)listener->reply_dest)) {
                    kmsg_free(kmsg);
                    return MACH_RCV_BODY_ERROR;
                }
            }
            /* CAS has one immutable OOL source. Only allocate receiver VM on
             * delivery, so dropping a reply needs no OOL cleanup. Never put
             * the address of server rodata into the caller's receive buffer. */
            if (kmsg->is_cas_reply && kmsg->is_complex) {
                uint8_t *desc = kmsg->data + sizeof(mach_msg_base_t);
                mach_msg_ool_descriptor_t ool;
                memcpy(&ool, desc, sizeof(ool));
                uint64_t addr = 0;
                ipc_unlock();
                int kr = mach_vm_allocate(0x103, &addr, ool.size, 1 /* ANYWHERE */);
                if (kr == KERN_SUCCESS) {
                    memcpy((void *)(uintptr_t)addr, (const void *)(uintptr_t)ool.address, ool.size);
                }
                ipc_lock();
                if (kr != KERN_SUCCESS) {
                    kmsg_free(kmsg);
                    return MACH_RCV_BODY_ERROR;
                }
                memcpy(desc, &addr, sizeof(addr));
            }
            if (kmsg->trust_frame) {
                ipc_unlock();
                int ready = trust_bridge_materialize(kmsg->trust_frame, (void *)kmsg->data);
                ipc_lock();
                if (!ready) {
                    kmsg_free(kmsg);
                    return MACH_RCV_BODY_ERROR;
                }
            }
            uint8_t *dst = (uint8_t *)msg;
            for (uint32_t i = 0; i < kmsg->size; i++) {
                dst[i] = kmsg->data[i];
            }

            mach_msg_header_t *out_hdr = (mach_msg_header_t *)msg;
            /* The destination is the actual receiving member, including for
             * kernel notifications. Message IDs do not confer any rights. */
            unsigned dest_type = ipc_delivered_type(MACH_MSGH_BITS_REMOTE(out_hdr->msgh_bits));
            out_hdr->msgh_local_port = member_name;
            int receive_status = MACH_MSG_SUCCESS;
            if (kmsg->is_iokit_event_create) {
                struct ipc_port *event = ipc_desc_load_port(kmsg->data + 44);
                uint64_t name = ipc_copyout_owned(event, MACH_MSG_TYPE_PORT_SEND);
                memcpy(dst + 44, &name, sizeof(name));
                if (name) kmsg->is_iokit_event_create = 0;
                else receive_status = MACH_RCV_BODY_ERROR;
            }
            /* M6: only copy out a reply port that is still the same live
             * port recorded at send time; a destroyed port delivers NULL. */
            if (kmsg->reply_port && kmsg->reply_port->in_use && kmsg->reply_port->gen == kmsg->reply_gen) {
                out_hdr->msgh_remote_port = ipc_copyout_owned(kmsg->reply_port, kmsg->reply_type);
                if (out_hdr->msgh_remote_port) kmsg->reply_port = NULL;
                else receive_status = MACH_RCV_HEADER_ERROR;
            } else {
                out_hdr->msgh_remote_port = MACH_PORT_NULL;
            }
            out_hdr->msgh_voucher_port = MACH_PORT_NULL;
            out_hdr->msgh_bits = MACH_MSGH_BITS(out_hdr->msgh_remote_port ? kmsg->reply_type : 0, dest_type);

            /* Rewrite descriptors for receiver */
            if (kmsg->trust_frame) {
                if (kmsg->trust_frame->ool || kmsg->trust_frame->count)
                    out_hdr->msgh_bits |= MACH_MSGH_BITS_COMPLEX;
            } else if (kmsg->is_cas_reply) {
                out_hdr->msgh_bits = MACH_MSGH_BITS(0, kmsg->reply_type);
                if (kmsg->is_complex) out_hdr->msgh_bits |= MACH_MSGH_BITS_COMPLEX;
            } else if (kmsg->is_listener_checkin) {
                mach_port_name_t name = ipc_launchd_copyout_listener_locked(&launchd_listeners[kmsg->listener_index]);
                if (name == MACH_PORT_NULL) {
                    kmsg_free(kmsg);
                    return MACH_RCV_BODY_ERROR;
                }
                mach_msg_base_t *base = (mach_msg_base_t *)dst;
                mach_msg_port_descriptor_t *desc = (mach_msg_port_descriptor_t *)(base + 1);
                desc->name = name;
                desc->disposition = MACH_MSG_TYPE_PORT_RECEIVE;
                out_hdr->msgh_bits |= MACH_MSGH_BITS_COMPLEX;
            } else if (kmsg->is_complex) {
                out_hdr->msgh_bits |= MACH_MSGH_BITS_COMPLEX;
                mach_msg_body_t *body = (mach_msg_body_t *)(dst + sizeof(mach_msg_header_t));
                uint32_t count = body->msgh_descriptor_count;
                uint8_t *desc_ptr = (uint8_t *)(body + 1);
                /* 067 lane 09: defense in depth. The pre-copy
                 * validation above already checked this table, so
                 * this guard never fires on good traffic. */
                const uint8_t *msg_end = dst + kmsg->size;

                for (uint32_t i = 0; i < count; i++) {
                    if (!ipc_desc_fits(desc_ptr, msg_end, 12)) {
                        kmsg_free(kmsg);
                        return MACH_RCV_INVALID_TYPE;
                    }
                    uint8_t type = desc_ptr[11];
                    if (type == MACH_MSG_PORT_DESCRIPTOR || type == MACH_MSG_GUARDED_PORT_DESCRIPTOR) {
                        /* M6: validate (slot index, generation); a destroyed
                         * port delivers MACH_PORT_NULL (all branches below
                         * already guard on cp). */
                        struct ipc_port *cp = ipc_desc_load_port(desc_ptr);
                        uint8_t disp = desc_ptr[10];
                        mach_port_name_t delivered_name = MACH_PORT_NULL;
                        uint8_t delivered_disp = ipc_delivered_type(disp);
                        size_t off = (size_t)(desc_ptr - dst);
                        if (cp) {
                            if (off < kmsg->owned_desc_end)
                                delivered_name = ipc_copyout_owned(cp, delivered_disp);
                            else delivered_name = ipc_right_copyout(cp, delivered_disp);
                            if (delivered_name) {
                                ipc_desc_store_port(kmsg->data + off, NULL);
                                if (disp == MACH_MSG_TYPE_MOVE_RECEIVE) {
                                    cp->receive_destination = NULL;
                                    cp->has_receive_right = 1;
                                    if (cp->queue_head) ipc_enqueue_hook_deferred(delivered_name, cp->queue_head->size);
                                    ipc_notify_all();
                                }
                            } else receive_status = MACH_RCV_BODY_ERROR;
                            /* launchd makes probe lookup rights at delivery. Dropping a
                             * reply costs no send right; repeat lookups share one send
                             * entry and only add user references to it. */
                            if (delivered_name && kmsg->is_launchd && disp == MACH_MSG_TYPE_MAKE_SEND) {
                                cp->mscount++;
                                if (ipc_entry_lookup(delivered_name)->urefs == 1) cp->srights++;
                            }
                        }
                        *(mach_port_t *)desc_ptr = delivered_name;
                        *(uint32_t *)(desc_ptr + 4) = 0;
                        desc_ptr[10] = delivered_disp;
                        desc_ptr += 12;
                    } else if (type == MACH_MSG_OOL_DESCRIPTOR || type == MACH_MSG_OOL_VOLATILE_DESCRIPTOR) {
                        /* 067 lane 09: the size field lives at offset
                         * 12, so a 12-byte descriptor is not enough
                         * to read it. */
                        if (!ipc_desc_fits(desc_ptr, msg_end, 16)) {
                            kmsg_free(kmsg);
                            return MACH_RCV_INVALID_TYPE;
                        }
                        /* This single-space receiver takes the VM copy made at
                         * send. The caller now owns it independent of kmsg. */
                        uint64_t empty = 0;
                        memcpy(kmsg->data + (desc_ptr - dst), &empty, sizeof(empty));
                        desc_ptr[8] = 1; /* mach_msg_destroy releases the receiver's mapping */
                        desc_ptr += 16;
                    } else if (type == MACH_MSG_OOL_PORTS_DESCRIPTOR) {
                        desc_ptr += 24;
                    } else {
                        desc_ptr += 12;
                    }
                }
            }

            /* Append trailer aligned to 4 */
            uint8_t *trailer_ptr = dst + ((kmsg->size + 3) & ~3);
            ipc_fill_trailer(trailer_ptr, trailer_size, kmsg->seqno, recv_port, kmsg->is_launchd, kmsg->is_kernel_notification);
            if (kmsg->trust_pid) trust_bridge_trailer(trailer_ptr, trailer_size, kmsg);
            out_hdr->msgh_size = kmsg->size;

            if (g_ipc_trace) {
                ipc_print_str("[ipc] rcv ctx=0x");
                ipc_print_hex(recv_port ? recv_port->context : 0);
                ipc_print_str(" tsz=");
                ipc_print_uint(trailer_size);
                ipc_print_str(" id=");
                ipc_print_uint(out_hdr->msgh_id);
                ipc_print_str(" local=0x");
                ipc_print_hex(member_name);
                ipc_print_str(" size=");
                ipc_print_uint(kmsg->size);
                ipc_print_str("\n");
            }

            kmsg_free(kmsg);
            return receive_status;
        }

        /* Check if receive port died */
        struct ipc_entry *cur_e = ipc_entry_lookup(rcv_name);
        if (!cur_e || !(cur_e->type & (MACH_PORT_TYPE_RECEIVE | MACH_PORT_TYPE_PORT_SET))) {
            return MACH_RCV_PORT_DIED;
        }
        rcv_entry = cur_e;

        if (rcv_entry->type & MACH_PORT_TYPE_RECEIVE) {
            if (!rcv_entry->port || !rcv_entry->port->has_receive_right) {
                return MACH_RCV_PORT_DIED;
            }
            /* XNU: a receive on a reply port with no outstanding send(-once) rights just blocks (the right
             * may still be in flight inside a queued request). Returning MACH_RCV_PORT_DIED here let
             * libdispatch's send_and_wait_for_reply return early while its stack dwr was still queued
             * (stale stack dmsg crash in libxpc's handler, task 023 follow-up). */
        }

        /* Timeout check */
        if (option & MACH_RCV_TIMEOUT) {
            if (now >= caller_deadline) {
                return MACH_RCV_TIMED_OUT;
            }
        }

        /* Calculate futex sleep deadline */
        uint64_t earliest_timer = ipc_earliest_timer_locked(rcv_entry, rcv_name);
        uint64_t wait_until = 0;

        if (option & MACH_RCV_TIMEOUT) wait_until = caller_deadline;
        if (earliest_timer > 0 && (wait_until == 0 || earliest_timer < wait_until)) {
            wait_until = earliest_timer;
        }

        struct {
            long tv_sec;
            long tv_nsec;
        } ts;
        void *ts_ptr = NULL;

        if (wait_until > 0) {
            if (wait_until <= now) {
                /* Loop directly */
                continue;
            }
            uint64_t delta_ticks = wait_until - now;
            uint64_t delta_ns = (delta_ticks * tb.numer) / tb.denom;
            ts.tv_sec = (long)(delta_ns / 1000000000ULL);
            ts.tv_nsec = (long)(delta_ns % 1000000000ULL);
            ts_ptr = &ts;
        }

        uint32_t saved_gen = __atomic_load_n(&g_ipc_generation, __ATOMIC_SEQ_CST);
        if (g_ipc_trace) {
            uint64_t *fp = (uint64_t *)__builtin_frame_address(0);
            ipc_print_str("[ipc] rcv WAIT port=0x");
            ipc_print_hex(rcv_name);
            ipc_print_str(" opt=0x");
            ipc_print_hex((uint32_t)option);
            ipc_print_str(" to=");
            ipc_print_uint(timeout);
            for (int f = 0; f < 8 && fp && ((uintptr_t)fp > 0x1000) && (((uintptr_t)fp & 7) == 0); f++) {
                ipc_print_str(" lr");
                ipc_print_uint(f);
                ipc_print_str("=0x");
                ipc_print_hex(fp[1] & 0xffffffffffffULL);
                fp = (uint64_t *)fp[0];
            }
            ipc_print_str("\n");
        }
        ipc_unlock();
        sys4(SYS_futex, (long)&g_ipc_generation, FUTEX_WAIT_PRIVATE, saved_gen, (long)ts_ptr);
        ipc_lock();

        /* Re-validate entry after waking up */
        rcv_entry = ipc_entry_lookup(rcv_name);
        if (!rcv_entry || !(rcv_entry->type & (MACH_PORT_TYPE_RECEIVE | MACH_PORT_TYPE_PORT_SET))) {
            return MACH_RCV_PORT_DIED;
        }
    }
}

/* A raw service thread must not run the caller-side UI hooks in ipc_msg. */
int ipc_service_send(mach_msg_header_t *msg, uint32_t size) {
    ipc_lock();
    int rc = ipc_send_locked(msg, size, MACH_SEND_MSG | MACH_SEND_TIMEOUT);
    ipc_unlock();
    return rc;
}

/* Server-initiated callouts of in-process services (fakeboard scene create, settings updates): queued by the
 * service under ipc_lock, delivered here with ordinary sends after the lock is dropped. */
static void ipc_svc_pump(void) {
    extern int fakeboard_next_callout(uint8_t *buf, uint32_t cap, uint32_t *out_len, uint32_t *out_msgh_id);
    static uint8_t cbuf[8192];
    for (int n = 0; n < 16; n++) {
        uint32_t len = 0, id = 0;
        if (fakeboard_next_callout(cbuf, sizeof(cbuf), &len, &id) != 1) break;
        mach_msg_header_t *h = (mach_msg_header_t *)cbuf;
        if (g_ipc_trace) {
            ipc_print_str("[ipc] svc callout -> 0x"); ipc_print_hex(h->msgh_remote_port);
            ipc_print_str(" id=0x"); ipc_print_hex(id); ipc_print_str(" len="); ipc_print_uint(len); ipc_print_str("\n");
        }
        ipc_lock();
        int r = ipc_send_locked(h, len, MACH_SEND_MSG);
        ipc_unlock();
        if (r != MACH_MSG_SUCCESS && g_ipc_trace) {
            ipc_print_str("[ipc] svc callout send FAIL 0x"); ipc_print_hex((uint32_t)r); ipc_print_str("\n");
        }
    }
}

/* XNU: a MACH_SEND_TIMEOUT send with timeout 0 to a full queue returns
 * MACH_SEND_TIMED_OUT and queues nothing (send-once messages ignore qlimit).
 * CFRunLoopWakeUp and libdispatch's main-queue poke send header-only
 * messages this way to qlimit-1 ports so that wakeups coalesce; queueing
 * every one made a busy main thread run one extra run-loop iteration per
 * stale wakeup and pinned a kmsg each. Only this non-blocking header-only
 * shape is limited: other local sends still never wait, and a sender that
 * asked for a send-possible notification (MACH_SEND_NOTIFY) is not refused. */
static int ipc_wakeup_queue_full_locked(const mach_msg_header_t *h, uint32_t send_size,
                                        uint64_t option, uint32_t timeout) {
    if (!(option & MACH_SEND_TIMEOUT) || timeout || (option & MACH_SEND_NOTIFY)) return 0;
    if (send_size != sizeof(mach_msg_header_t) || (h->msgh_bits & MACH_MSGH_BITS_COMPLEX) ||
        h->msgh_local_port != MACH_PORT_NULL) return 0;
    unsigned disp = MACH_MSGH_BITS_REMOTE(h->msgh_bits);
    if (disp != MACH_MSG_TYPE_COPY_SEND && disp != MACH_MSG_TYPE_MAKE_SEND) return 0;
    struct ipc_entry *e = ipc_entry_lookup(h->msgh_remote_port);
    struct ipc_port *p = e ? e->port : NULL;
    return p && p->kobject_kind == PORT_KOBJECT_NONE && p->has_receive_right &&
           p->qlimit && p->msgcount >= p->qlimit;
}

int ipc_msg(void *msg, uint64_t option, uint32_t send_size, uint32_t rcv_size,
            mach_port_name_t rcv_name, uint32_t timeout, mach_port_name_t notify,
            void *scatter, uint32_t scatter_size) {
    (void)notify; (void)scatter; (void)scatter_size;
    if (!g_ipc_inited) ipc_init();

    int send_ret = MACH_MSG_SUCCESS;
    if (option & MACH_SEND_MSG) {
        if (!msg) return MACH_SEND_INVALID_HEADER;
        mach_msg_header_t *shdr = (mach_msg_header_t *)msg;
        if (send_size == 0) send_size = shdr->msgh_size;
        uint32_t sid = shdr->msgh_id;
        uint32_t sdest = shdr->msgh_remote_port;
        uint32_t slocal = shdr->msgh_local_port;
        ipc_lock();
        send_ret = ipc_wakeup_queue_full_locked(shdr, send_size, option, timeout)
                 ? MACH_SEND_TIMED_OUT : ipc_send_locked(shdr, send_size, option);
        if (send_ret == MACH_SEND_TIMED_OUT && (!(option & MACH_SEND_TIMEOUT) || timeout)) {
            /* The remote transaction rolled back on EAGAIN. Hold a private
             * fd while sleeping outside ipc_lock, then revalidate all rights. */
            int64_t deadline = (option & MACH_SEND_TIMEOUT) ? relay_now_ns() + (int64_t)timeout * 1000000 : -1;
            uint32_t token[2];
            ipc_desc_store_port((void *)token, ipc_port_from_name(sdest));
            while (send_ret == MACH_SEND_TIMED_OUT) {
                struct ipc_port *p = ipc_port_from_name(sdest);
                if (!p || !p->relay_watch) break;
                int pollfd = (int)sys3(SYS_fcntl, g_relay_slots[p->relay_watch - 1].fd, 1030 /* F_DUPFD_CLOEXEC */, 0);
                if (pollfd < 0) { send_ret = MACH_SEND_NO_BUFFER; break; }
                ipc_unlock();
                int ready = relay_wait_send(pollfd, deadline);
                sys1(SYS_close, pollfd);
                ipc_lock();
                if (!ipc_desc_load_port((void *)token) || ipc_desc_load_port((void *)token) != ipc_port_from_name(sdest)) {
                    send_ret = MACH_SEND_INVALID_DEST;
                    break;
                }
                if (!ready) break;
                send_ret = ipc_send_locked(shdr, send_size, option);
            }
        }
        if (__atomic_load_n(&g_ipc_wake_trace, __ATOMIC_RELAXED) && send_size == 0x18 && sid == 0 &&
            slocal == MACH_PORT_NULL && (option & MACH_SEND_TIMEOUT) && !(option & MACH_RCV_MSG))
            ipc_wake_trace_send_locked(sdest, send_ret);
        if (g_ipc_trace && send_ret != MACH_MSG_SUCCESS) {
            uint64_t *fp = (uint64_t *)__builtin_frame_address(0);
            uint64_t caller_lr = (fp && fp[0]) ? ((uint64_t *)fp[0])[1] : 0;
            ipc_print_str("[ipc] send id=");
            ipc_print_uint(sid);
            ipc_print_str(" dest=0x");
            ipc_print_hex(sdest);
            ipc_print_str(" local=0x");
            ipc_print_hex(slocal);
            ipc_print_str(" size=");
            ipc_print_uint(send_size);
            ipc_print_str(" kr=0x");
            ipc_print_hex((uint32_t)send_ret);
            ipc_print_str(" lr=0x");
            ipc_print_hex(caller_lr);
            ipc_print_str("\n");
        }
        ipc_unlock();
        g_svc_pump_pending = 0; ipc_svc_pump(); /* cheap when the fakeboard queue is empty */
        {   /* IOSWINE_SNAPSHOT: arm the window snapshot pump once libdispatch is live (first svc send). */
            static unsigned total_sends;
            unsigned send_no = __atomic_add_fetch(&total_sends, 1, __ATOMIC_RELAXED);
            /* __libkernel_init_late is never called by the iOS 26 libSystem: run it here once
             * libdispatch is live (snapshot pump, carender, CADisplayLink hooks). The
             * CADisplayLink install is retried later in case QuartzCore was not up yet. */
            if (send_no == 50) {
#if defined(__APPLE__)
                /* The guest runs __libkernel_init_late here, which arms
                 * snapshot_init, carender_init (IOSWINE_CARENDER=1) and the
                 * CADisplayLink hooks. No separate carender_init() call. */
                extern void __libkernel_init_late(const void *arg);
                __libkernel_init_late(0);
#else
                /* Host tests have no init_late call, so arm carender here
                 * alongside snapshot_init (same once-only send-50 site).
                 * carender_init has its own once-guard; the two paths
                 * never both run. */
                extern void snapshot_init(void); snapshot_init();
                extern void carender_init(void); carender_init();
#endif
            }
#if defined(__APPLE__)
            /* TextInputUI, AppTrackingTransparency, and CoreLocation may load lazily: keep retrying hooks */
            if (send_no > 200 && send_no % 50 == 0) {
                extern int tuikb_lock_install_hooks(void);
                extern int tuikb_validate_install_hooks(void);
                extern int att_tracking_install_hooks(void);
                extern int corelocation_install_hooks(void);
                tuikb_lock_install_hooks();
                tuikb_validate_install_hooks();
                att_tracking_install_hooks();
                corelocation_install_hooks();
                extern int uttype_registry_install_hooks(void);
                uttype_registry_install_hooks();
                extern int bg_urlsession_install_hooks(void);
                bg_urlsession_install_hooks();
                extern int lsd_open_hooks_install(void);
                lsd_open_hooks_install();
                extern int volume_space_install(void);
                volume_space_install();
            }
#endif
            if (send_no == 200) {
#if defined(__APPLE__)
                extern int cadisplay_link_install_hooks(void);
                cadisplay_link_install_hooks();
                extern int tuikb_lock_install_hooks(void);
                tuikb_lock_install_hooks();
                extern int mainscreen_install_hooks(void);
                mainscreen_install_hooks();
                extern int att_tracking_install_hooks(void);
                att_tracking_install_hooks();
                extern int corelocation_install_hooks(void);
                corelocation_install_hooks();
                extern int uttype_registry_install_hooks(void);
                uttype_registry_install_hooks();
                extern int bg_urlsession_install_hooks(void);
                bg_urlsession_install_hooks();
#else           /* host tests link ipc.c without cadisplay.c */
                extern int cadisplay_link_install_hooks(void) __attribute__((weak));
                if (cadisplay_link_install_hooks) cadisplay_link_install_hooks();
                extern int tuikb_lock_install_hooks(void) __attribute__((weak));
                if (tuikb_lock_install_hooks) tuikb_lock_install_hooks();
                extern int mainscreen_install_hooks(void) __attribute__((weak));
                if (mainscreen_install_hooks) mainscreen_install_hooks();
                extern int att_tracking_install_hooks(void) __attribute__((weak));
                if (att_tracking_install_hooks) att_tracking_install_hooks();
                extern int corelocation_install_hooks(void) __attribute__((weak));
                if (corelocation_install_hooks) corelocation_install_hooks();
                extern int uttype_registry_install_hooks(void) __attribute__((weak));
                if (uttype_registry_install_hooks) uttype_registry_install_hooks();
                extern int bg_urlsession_install_hooks(void) __attribute__((weak));
                if (bg_urlsession_install_hooks) bg_urlsession_install_hooks();
#endif
            }
        }
        if (g_ipc_trace && send_ret == MACH_MSG_SUCCESS) {
            const mach_msg_header_t *sh = (const mach_msg_header_t *)msg;
            ipc_print_str("[ipc] send ok remote=0x"); ipc_print_hex(sh->msgh_remote_port);
            ipc_print_str(" local=0x"); ipc_print_hex(sh->msgh_local_port);
            ipc_print_str(" id=0x"); ipc_print_hex((uint32_t)sh->msgh_id);
            ipc_print_str(" size="); ipc_print_uint(sh->msgh_size);
            ipc_print_str("\n");
        }
        if (send_ret != MACH_MSG_SUCCESS) {
            if (g_ipc_trace) {
                uint64_t *fp = (uint64_t *)__builtin_frame_address(0);
                ipc_print_str("[ipc] send FAIL ret=0x"); ipc_print_hex((uint32_t)send_ret);
                ipc_print_str(" remote=0x"); ipc_print_hex(((mach_msg_header_t *)msg)->msgh_remote_port);
                ipc_print_str(" id="); ipc_print_uint((uint32_t)((mach_msg_header_t *)msg)->msgh_id);
                for (int f = 0; f < 6 && fp && ((uintptr_t)fp > 0x1000) && (((uintptr_t)fp & 7) == 0); f++) {
                    ipc_print_str(" lr=0x"); ipc_print_hex(fp[1] & 0xffffffffffffULL); fp = (uint64_t *)fp[0];
                }
                ipc_print_str("\n");
            }
            return send_ret;
        }
    }

    if (option & MACH_RCV_MSG) {
        if (!msg) return MACH_RCV_HEADER_ERROR;
        void *rcv_buf = scatter ? scatter : msg;
        uint32_t eff_rcv_size = (scatter && scatter_size) ? scatter_size : rcv_size;
        if (rcv_name == MACH_PORT_NULL) rcv_name = ((mach_msg_header_t *)msg)->msgh_local_port;
        if (eff_rcv_size == 0) eff_rcv_size = ((mach_msg_header_t *)msg)->msgh_size;
        ipc_lock();
        int wake_trace = __atomic_load_n(&g_ipc_wake_trace, __ATOMIC_RELAXED);
        int wake_slot = wake_trace ? ipc_wake_waiter_add_locked(rcv_name) : -1;
        int rcv_ret = ipc_rcv_locked(rcv_buf, option, eff_rcv_size, rcv_name, timeout);
        ipc_wake_waiter_del_locked(wake_slot);
        ipc_unlock();
        if (wake_trace && rcv_ret == MACH_MSG_SUCCESS) {
            const mach_msg_header_t *rh = (const mach_msg_header_t *)rcv_buf;
            if (rh->msgh_size == 0x18 && rh->msgh_id == 0 && rh->msgh_local_port != rcv_name)
                ipc_wake_trace_rcv(rcv_name, rh);
        }
        if (g_ipc_trace && rcv_ret != MACH_MSG_SUCCESS) {
            uint64_t *fp = (uint64_t *)__builtin_frame_address(0);
            ipc_print_str("[ipc] rcv FAIL port=0x"); ipc_print_hex(rcv_name);
            ipc_print_str(" ret=0x"); ipc_print_hex((uint32_t)rcv_ret);
            ipc_print_str(" opt=0x"); ipc_print_hex((uint32_t)option);
            for (int f = 0; f < 6 && fp && ((uintptr_t)fp > 0x1000) && (((uintptr_t)fp & 7) == 0); f++) {
                ipc_print_str(" lr=0x"); ipc_print_hex(fp[1] & 0xffffffffffffULL); fp = (uint64_t *)fp[0];
            }
            ipc_print_str("\n");
        }
        return rcv_ret;
    }

    return MACH_MSG_SUCCESS;
}

int ipc_msg2(void *data, uint64_t options, uint64_t msgh_bits_and_send_size, uint64_t msgh_remote_and_local_port,
             uint64_t msgh_voucher_and_id, uint64_t desc_count_and_rcv_name, uint64_t rcv_size_and_priority, uint64_t timeout) {
    void *msg_buf = data;
    void *rcv_buf = NULL;
    uint32_t send_size = (uint32_t)(msgh_bits_and_send_size >> 32);
    uint32_t rcv_size = (uint32_t)rcv_size_and_priority;
    mach_port_name_t rcv_name = (mach_port_name_t)(desc_count_and_rcv_name >> 32);

    /* MACH_MSG2_VECTOR = 0x100000000ULL */
    if ((options & 0x100000000ULL) && data) {
        struct {
            uint64_t msgv_data;
            uint64_t msgv_rcv_addr;
            uint32_t msgv_send_size;
            uint32_t msgv_rcv_size;
        } *vec = data;
        msg_buf = (void *)vec->msgv_data;
        if (vec->msgv_rcv_addr) rcv_buf = (void *)vec->msgv_rcv_addr;
        send_size = vec->msgv_send_size;
        rcv_size = vec->msgv_rcv_size;
    }

    if (msg_buf && (options & MACH_SEND_MSG)) {
        mach_msg_header_t *h = (mach_msg_header_t *)msg_buf;
        if ((uint32_t)msgh_bits_and_send_size != 0)
            h->msgh_bits = (uint32_t)msgh_bits_and_send_size;
        if (send_size != 0)
            h->msgh_size = send_size;
        else
            send_size = h->msgh_size;
        if (msgh_remote_and_local_port != 0) {
            h->msgh_remote_port = (mach_port_t)msgh_remote_and_local_port;
            h->msgh_local_port = (mach_port_t)(msgh_remote_and_local_port >> 32);
        }
        if (msgh_voucher_and_id != 0) {
            h->msgh_voucher_port = (mach_port_name_t)msgh_voucher_and_id;
            h->msgh_id = (mach_msg_id_t)(msgh_voucher_and_id >> 32);
        }
    }
    if (rcv_name == 0 && msg_buf) {
        mach_msg_header_t *h = (mach_msg_header_t *)msg_buf;
        rcv_name = h->msgh_local_port;
    }

    return ipc_msg(msg_buf, options, send_size, rcv_size, rcv_name, (uint32_t)timeout, 0, rcv_buf, rcv_size);
}

void ipc_msg_destroy(void *msg) {
    if (!msg) return;
    mach_msg_header_t *h = (mach_msg_header_t *)msg;
    uint32_t remote_type = MACH_MSGH_BITS_REMOTE(h->msgh_bits);
    if (h->msgh_remote_port != MACH_PORT_NULL) {
        if (remote_type == MACH_MSG_TYPE_PORT_SEND || remote_type == MACH_MSG_TYPE_PORT_SEND_ONCE) {
            ipc_port_deallocate(ipc_task_self(), h->msgh_remote_port);
        }
    }
    if (h->msgh_bits & MACH_MSGH_BITS_COMPLEX) {
        mach_msg_body_t *body = (mach_msg_body_t *)((uint8_t *)msg + sizeof(mach_msg_header_t));
        uint32_t count = body->msgh_descriptor_count;
        uint8_t *desc_ptr = (uint8_t *)(body + 1);
        /* 067 lane 09: bound the walk at the end of the message,
         * like the send and receive walks. A corrupt count used to
         * walk desc_ptr off the end of the buffer. */
        const uint8_t *msg_end = (const uint8_t *)msg + h->msgh_size;

        for (uint32_t i = 0; i < count; i++) {
            if (!ipc_desc_fits(desc_ptr, msg_end, 12)) break;
            uint8_t type = desc_ptr[11];
            if (type == MACH_MSG_PORT_DESCRIPTOR || type == MACH_MSG_GUARDED_PORT_DESCRIPTOR) {
                mach_port_name_t name = *(mach_port_name_t *)desc_ptr;
                uint8_t disp = desc_ptr[10];
                if (name != MACH_PORT_NULL) {
                    if (disp == MACH_MSG_TYPE_PORT_RECEIVE) {
                        ipc_port_mod_refs(ipc_task_self(), name, MACH_PORT_RIGHT_RECEIVE, -1);
                    } else if (disp == MACH_MSG_TYPE_PORT_SEND || disp == MACH_MSG_TYPE_PORT_SEND_ONCE) {
                        ipc_port_deallocate(ipc_task_self(), name);
                    }
                }
                desc_ptr += 12;
            } else if (type == MACH_MSG_OOL_DESCRIPTOR || type == MACH_MSG_OOL_VOLATILE_DESCRIPTOR) {
                uint8_t deallocate;
                uint64_t addr;
                uint32_t sz;
                /* 067 lane 09: the size field lives at offset 12. */
                if (!ipc_desc_fits(desc_ptr, msg_end, 16)) break;
                deallocate = desc_ptr[8];
                /* 067 lane 09: memcpy, not a direct 8-byte load: the
                 * OOL address sits at offset 28, 4-aligned. */
                memcpy(&addr, desc_ptr, sizeof addr);
                sz = *(uint32_t *)(desc_ptr + 12);
                /* 067 lane 09: XNU only deallocates an OOL region
                 * when the descriptor's deallocate flag is set. The
                 * old code deallocated unconditionally, so destroying
                 * a failed send unmapped a live buffer the sender
                 * still owned. And only deallocate a range that is
                 * still mapped: a second destroy of the same message
                 * used to unmap whatever had been mapped over the
                 * freed range since. A skipped deallocate leaks the
                 * sender's buffer, which is the safe side. */
                if (deallocate && addr && ipc_range_mapped(addr, sz)) {
                    mach_vm_deallocate(0x103, addr, sz);
                }
                desc_ptr += 16;
            } else if (type == MACH_MSG_OOL_PORTS_DESCRIPTOR) {
                desc_ptr += 24;
            } else {
                desc_ptr += 12;
            }
        }
    }
}

mach_port_name_t ipc_mem_entry_create(const struct ipc_mem_entry *entry) {
    if (!entry || entry->fd < 0 || !entry->size) return MACH_PORT_NULL;
    if (!g_ipc_inited) ipc_init();
    ipc_lock();
    struct ipc_port *p = ipc_port_new(PORT_KOBJECT_MEM_ENTRY);
    if (!p) {
        ipc_unlock();
        return MACH_PORT_NULL;
    }
    mach_port_name_t name = MACH_PORT_NULL;
    struct ipc_entry *e = ipc_entry_new(&name);
    if (!e) {
        p->in_use = 0;
        ipc_unlock();
        return MACH_PORT_NULL;
    }
    e->port = p;
    e->type = MACH_PORT_TYPE_SEND;
    e->urefs = 1;
    p->srights = 1;
    p->has_receive_right = 0;
    p->mem = *entry;
    ipc_unlock();
    return name;
}

/* Caller holds ipc_lock (the synchronous svchost dispatch). Copy up to len
 * bytes from the start of a memory entry's region; diagnostics only. */
long ipc_mem_entry_peek_locked(mach_port_name_t name, void *buf, uint32_t len) {
    struct ipc_entry *e = ipc_entry_lookup(name);
    if (!buf || !e || !(e->type & MACH_PORT_TYPE_SEND) || !e->port || !e->port->in_use ||
        e->port->kobject_kind != PORT_KOBJECT_MEM_ENTRY)
        return -1;
    if ((uint64_t)len > e->port->mem.size) len = (uint32_t)e->port->mem.size;
#ifdef __linux__
    return pread(e->port->mem.fd, buf, len, (off_t)e->port->mem.offset);
#else
    return sys4(SYS_pread64, e->port->mem.fd, (long)buf, len, (long)e->port->mem.offset);
#endif
}

kern_return_t ipc_mem_entry_lookup(mach_port_name_t name, struct ipc_mem_entry *entry) {
    if (!entry) return KERN_INVALID_ARGUMENT;
    if (!g_ipc_inited) ipc_init();
    ipc_lock();
    struct ipc_entry *e = ipc_entry_lookup(name);
    if (!e || !(e->type & MACH_PORT_TYPE_SEND) || !e->port || !e->port->in_use ||
        e->port->kobject_kind != PORT_KOBJECT_MEM_ENTRY) {
        ipc_unlock();
        return KERN_INVALID_ARGUMENT;
    }
#ifdef SYS_fcntl
    int dup_fd = (int)sys3(SYS_fcntl, e->port->mem.fd, 1030 /* Linux F_DUPFD_CLOEXEC */, 0);
#else
    int dup_fd = fcntl(e->port->mem.fd, F_DUPFD_CLOEXEC, 0);
#endif
    if (dup_fd < 0) {
        ipc_unlock();
        return KERN_RESOURCE_SHORTAGE;
    }
    *entry = e->port->mem;
    entry->fd = dup_fd;
    ipc_unlock();
    return KERN_SUCCESS;
}

#ifndef KERN_TERMINATED
#define KERN_TERMINATED 37
#endif
#ifndef KERN_NOT_WAITING
#define KERN_NOT_WAITING 48
#endif
#ifndef KERN_OPERATION_TIMED_OUT
#define KERN_OPERATION_TIMED_OUT 49
#endif

static struct ipc_port *ipc_sem_port_locked(mach_port_name_t name) {
    struct ipc_entry *e = ipc_entry_lookup(name);
    if (!e || !(e->type & MACH_PORT_TYPE_SEND) || !e->port || !e->port->in_use ||
        e->port->kobject_kind != PORT_KOBJECT_SEMAPHORE ||
        e->port->sem_fd < 0 || e->port->sem_terminated) {
        return NULL;
    }
    return e->port;
}

static kern_return_t ipc_sem_post_fd(int fd, uint64_t count) {
    if (!count) return KERN_SUCCESS;
    long n;
    do { n = ipc_raw_write(fd, &count, sizeof(count)); } while (n == -4 /* EINTR */);
    return n == (long)sizeof(count) ? KERN_SUCCESS : KERN_FAILURE;
}

static long ipc_sem_try_read_fd(int fd) {
    uint64_t val = 0;
    long n;
    do { n = ipc_raw_read(fd, &val, sizeof(val)); } while (n == -4 /* EINTR */);
    return n;
}

kern_return_t ipc_sem_create(int policy, int value, mach_port_name_t *out_name) {
    (void)policy;
    if (!out_name || value < 0) return KERN_INVALID_ARGUMENT;
    *out_name = MACH_PORT_NULL;
    if (!g_ipc_inited) ipc_init();
    /* EFD_SEMAPHORE (0x1) | EFD_NONBLOCK (04000) | EFD_CLOEXEC (02000000) */
    int fd = (int)ipc_raw_eventfd2((unsigned int)value, 0x1 | 04000 | 02000000);
    if (fd < 0) return KERN_RESOURCE_SHORTAGE;
    ipc_lock();
    struct ipc_port *p = ipc_port_new(PORT_KOBJECT_SEMAPHORE);
    if (!p) {
        ipc_unlock();
        sys1(SYS_close, fd);
        return KERN_RESOURCE_SHORTAGE;
    }
    mach_port_name_t name = MACH_PORT_NULL;
    struct ipc_entry *e = ipc_entry_new(&name);
    if (!e) {
        p->in_use = 0;
        ipc_unlock();
        sys1(SYS_close, fd);
        return KERN_RESOURCE_SHORTAGE;
    }
    e->port = p;
    e->type = MACH_PORT_TYPE_SEND;
    e->urefs = 1;
    p->srights = 1;
    p->has_receive_right = 0;
    p->sem_fd = fd;
    p->sem_waiters = 0;
    p->sem_terminated = 0;
    *out_name = name;
    ipc_unlock();
    return KERN_SUCCESS;
}

kern_return_t ipc_sem_destroy(mach_port_name_t name) {
    if (!g_ipc_inited) ipc_init();
    ipc_lock();
    struct ipc_entry *e = ipc_entry_lookup(name);
    struct ipc_port *p = e ? e->port : NULL;
    if (!e || !(e->type & MACH_PORT_TYPE_SEND) || !p || !p->in_use ||
        p->kobject_kind != PORT_KOBJECT_SEMAPHORE || p->sem_terminated) {
        ipc_unlock();
        return KERN_INVALID_ARGUMENT;
    }
    p->sem_terminated = 1;
    if (p->sem_waiters > 0 && p->sem_fd >= 0) {
        ipc_sem_post_fd(p->sem_fd, (uint64_t)p->sem_waiters);
    }
    e->urefs = 0;
    e->type &= ~MACH_PORT_TYPE_SEND;
    if (e->type == MACH_PORT_TYPE_NONE) ipc_entry_free(e);
    ipc_release_send_locked(p);
    ipc_unlock();
    return KERN_SUCCESS;
}

kern_return_t ipc_sem_signal(mach_port_name_t name) {
    if (!g_ipc_inited) ipc_init();
    ipc_lock();
    struct ipc_port *p = ipc_sem_port_locked(name);
    kern_return_t kr = p ? ipc_sem_post_fd(p->sem_fd, 1) : KERN_INVALID_ARGUMENT;
    ipc_unlock();
    return kr;
}

kern_return_t ipc_sem_signal_all(mach_port_name_t name) {
    if (!g_ipc_inited) ipc_init();
    ipc_lock();
    struct ipc_port *p = ipc_sem_port_locked(name);
    kern_return_t kr = KERN_INVALID_ARGUMENT;
    if (p) {
        kr = p->sem_waiters ? ipc_sem_post_fd(p->sem_fd, (uint64_t)p->sem_waiters) : KERN_SUCCESS;
    }
    ipc_unlock();
    return kr;
}

kern_return_t ipc_sem_signal_thread(mach_port_name_t name, mach_port_name_t thread) {
    (void)thread;
    if (!g_ipc_inited) ipc_init();
    ipc_lock();
    struct ipc_port *p = ipc_sem_port_locked(name);
    kern_return_t kr = KERN_INVALID_ARGUMENT;
    if (p) {
        kr = p->sem_waiters ? ipc_sem_post_fd(p->sem_fd, 1) : KERN_NOT_WAITING;
    }
    ipc_unlock();
    return kr;
}

kern_return_t ipc_sem_wait(mach_port_name_t wait_name, const mach_port_name_t *signal_name,
                           int has_timeout, uint32_t timeout_sec, int32_t timeout_nsec) {
    int poll_only = has_timeout && timeout_sec == 0 && timeout_nsec == 0;
    long deadline[2] = {0, 0};
    if (has_timeout && !poll_only) {
        if ((uint32_t)timeout_nsec >= 1000000000U) return KERN_INVALID_VALUE;
        if (ipc_raw_clock_mono(&deadline[0], &deadline[1]) < 0) return KERN_FAILURE;
        deadline[0] += (long)timeout_sec;
        deadline[1] += (long)timeout_nsec;
        if (deadline[1] >= 1000000000L) {
            deadline[1] -= 1000000000L;
            deadline[0]++;
        }
    }

    if (!g_ipc_inited) ipc_init();
    ipc_lock();
    struct ipc_port *wp = ipc_sem_port_locked(wait_name);
    struct ipc_port *sp = signal_name ? ipc_sem_port_locked(*signal_name) : NULL;
    if (!wp || (signal_name && !sp)) {
        ipc_unlock();
        return KERN_INVALID_ARGUMENT;
    }

    long rd = ipc_sem_try_read_fd(wp->sem_fd);
    if (rd == (long)sizeof(uint64_t)) {
        if (sp) ipc_sem_post_fd(sp->sem_fd, 1);
        ipc_unlock();
        return KERN_SUCCESS;
    }
    if (rd != -11 /* EAGAIN */) {
        ipc_unlock();
        return KERN_FAILURE;
    }
    if (poll_only) {
        if (sp) ipc_sem_post_fd(sp->sem_fd, 1);
        ipc_unlock();
        return KERN_OPERATION_TIMED_OUT;
    }

#ifdef SYS_fcntl
    int dup_fd = (int)sys3(SYS_fcntl, wp->sem_fd, 1030 /* Linux F_DUPFD_CLOEXEC */, 0);
#else
    int dup_fd = fcntl(wp->sem_fd, F_DUPFD_CLOEXEC, 0);
#endif
    if (dup_fd < 0) {
        ipc_unlock();
        return KERN_RESOURCE_SHORTAGE;
    }
    uint32_t saved_gen = wp->gen;
    wp->sem_waiters++;
    if (sp) ipc_sem_post_fd(sp->sem_fd, 1);
    ipc_unlock();

    kern_return_t kr = KERN_FAILURE;
    for (;;) {
        long rem[2] = {0, 0};
        const long *ts_arg = NULL;
        if (has_timeout) {
            long now_sec = 0, now_nsec = 0;
            if (ipc_raw_clock_mono(&now_sec, &now_nsec) < 0) {
                ipc_lock();
                if (wp->in_use && wp->gen == saved_gen && wp->sem_waiters) wp->sem_waiters--;
                ipc_unlock();
                kr = KERN_FAILURE;
                break;
            }
            rem[0] = deadline[0] - now_sec;
            rem[1] = deadline[1] - now_nsec;
            if (rem[1] < 0) {
                rem[1] += 1000000000L;
                rem[0]--;
            }
            if (rem[0] < 0 || (rem[0] == 0 && rem[1] == 0)) {
                ipc_lock();
                if (!wp->in_use || wp->gen != saved_gen || wp->sem_terminated) {
                    if (wp->in_use && wp->gen == saved_gen && wp->sem_waiters) wp->sem_waiters--;
                    kr = KERN_TERMINATED;
                } else {
                    rd = ipc_sem_try_read_fd(dup_fd);
                    if (wp->sem_waiters) wp->sem_waiters--;
                    kr = rd == (long)sizeof(uint64_t) ? KERN_SUCCESS : KERN_OPERATION_TIMED_OUT;
                }
                ipc_unlock();
                break;
            }
            ts_arg = rem;
        }

        short revents = 0;
        long pr = ipc_raw_ppoll(dup_fd, 1 /* POLLIN */, &revents, ts_arg);
        if (pr == -4 /* EINTR */) continue;

        ipc_lock();
        if (!wp->in_use || wp->gen != saved_gen || wp->sem_terminated) {
            if (wp->in_use && wp->gen == saved_gen && wp->sem_waiters) wp->sem_waiters--;
            ipc_unlock();
            kr = KERN_TERMINATED;
            break;
        }
        if (pr < 0) {
            if (wp->sem_waiters) wp->sem_waiters--;
            ipc_unlock();
            kr = KERN_FAILURE;
            break;
        }
        rd = ipc_sem_try_read_fd(dup_fd);
        if (rd == (long)sizeof(uint64_t)) {
            if (wp->sem_waiters) wp->sem_waiters--;
            ipc_unlock();
            kr = KERN_SUCCESS;
            break;
        }
        if (pr == 0) {
            if (wp->sem_waiters) wp->sem_waiters--;
            ipc_unlock();
            kr = KERN_OPERATION_TIMED_OUT;
            break;
        }
        if (rd != -11 /* EAGAIN */ || (revents & (8 | 16 | 32 /* POLLERR|POLLHUP|POLLNVAL */))) {
            if (wp->sem_waiters) wp->sem_waiters--;
            ipc_unlock();
            kr = KERN_FAILURE;
            break;
        }
        ipc_unlock();
    }
    sys1(SYS_close, dup_fd);
    return kr;
}

extern void set_errno(int err);
extern int linux_to_darwin_errno(long ret);
extern long lsk_copy_bytes(void *dst, const void *src, size_t size);
#ifdef __linux__
#pragma weak set_errno
#pragma weak linux_to_darwin_errno
#pragma weak lsk_copy_bytes
#endif

static void ipc_fileport_set_errno(int darwin_err) {
#ifdef __linux__
    if (set_errno) set_errno(darwin_err);
    else errno = darwin_err;
#else
    set_errno(darwin_err);
#endif
}

static int ipc_fileport_map_errno(long linux_ret) {
#ifdef __linux__
    if (linux_to_darwin_errno) return linux_to_darwin_errno(linux_ret);
    long e = linux_ret < 0 ? -linux_ret : linux_ret;
    return (int)e;
#else
    return linux_to_darwin_errno(linux_ret);
#endif
}

int lsk_fileport_makeport(int fd, uint32_t *port) __asm__("_fileport_makeport");
int lsk_fileport_makeport(int fd, uint32_t *port) {
    if (!port) {
        ipc_fileport_set_errno(14 /* EFAULT */);
        return -1;
    }
    if (fd < 0) {
        ipc_fileport_set_errno(9 /* EBADF */);
        return -1;
    }
#ifdef SYS_fcntl
    long dup_fd = sys3(SYS_fcntl, fd, 1030 /* Linux F_DUPFD_CLOEXEC */, 0);
#else
    long dup_fd = fcntl(fd, F_DUPFD_CLOEXEC, 0);
    if (dup_fd < 0) dup_fd = -(long)errno;
#endif
    if (dup_fd < 0) {
        ipc_fileport_set_errno(ipc_fileport_map_errno(dup_fd));
        return -1;
    }
    if (!g_ipc_inited) ipc_init();
    ipc_lock();
    struct ipc_port *p = ipc_port_new(PORT_KOBJECT_FILEPORT);
    if (!p) {
        ipc_unlock();
        sys1(SYS_close, dup_fd);
        ipc_fileport_set_errno(12 /* ENOMEM */);
        return -1;
    }
    mach_port_name_t name = MACH_PORT_NULL;
    struct ipc_entry *e = ipc_entry_new(&name);
    if (!e) {
        p->in_use = 0;
        ipc_unlock();
        sys1(SYS_close, dup_fd);
        ipc_fileport_set_errno(12 /* ENOMEM */);
        return -1;
    }
    e->port = p;
    e->type = MACH_PORT_TYPE_SEND;
    e->urefs = 1;
    p->srights = 1;
    p->has_receive_right = 0;
    p->fileport_fd = (int)dup_fd;
    ipc_unlock();

#ifdef __linux__
    if (lsk_copy_bytes) {
        if (lsk_copy_bytes(port, &name, sizeof(name)) < 0) {
            ipc_port_deallocate(ipc_task_self(), name);
            ipc_fileport_set_errno(14 /* EFAULT */);
            return -1;
        }
    } else {
        *port = name;
    }
#else
    if (lsk_copy_bytes(port, &name, sizeof(name)) < 0) {
        ipc_port_deallocate(ipc_task_self(), name);
        ipc_fileport_set_errno(14 /* EFAULT */);
        return -1;
    }
#endif
    return 0;
}

int ipc_fileport_fd_locked(uint32_t port);
int ipc_fileport_fd_locked(uint32_t port) {
    if (port == MACH_PORT_NULL || port == MACH_PORT_DEAD) return -1;
    struct ipc_entry *e = ipc_entry_lookup(port);
    if (!e || !(e->type & MACH_PORT_TYPE_SEND) || !e->port || !e->port->in_use ||
        e->port->kobject_kind != PORT_KOBJECT_FILEPORT || e->port->fileport_fd < 0)
        return -1;
    return e->port->fileport_fd;
}

int lsk_fileport_makefd(uint32_t port) __asm__("_fileport_makefd");
int lsk_fileport_makefd(uint32_t port) {
    if (port == MACH_PORT_NULL || port == MACH_PORT_DEAD) {
        ipc_fileport_set_errno(22 /* EINVAL */);
        return -1;
    }
    if (!g_ipc_inited) ipc_init();
    ipc_lock();
    struct ipc_entry *e = ipc_entry_lookup(port);
    if (!e || !(e->type & MACH_PORT_TYPE_SEND) || !e->port || !e->port->in_use ||
        e->port->kobject_kind != PORT_KOBJECT_FILEPORT || e->port->fileport_fd < 0) {
        ipc_unlock();
        ipc_fileport_set_errno(22 /* EINVAL */);
        return -1;
    }
#ifdef SYS_fcntl
    long new_fd = sys3(SYS_fcntl, e->port->fileport_fd, 0 /* Linux F_DUPFD */, 0);
#else
    long new_fd = fcntl(e->port->fileport_fd, F_DUPFD, 0);
    if (new_fd < 0) new_fd = -(long)errno;
#endif
    ipc_unlock();
    if (new_fd < 0) {
        ipc_fileport_set_errno(ipc_fileport_map_errno(new_fd));
        return -1;
    }
    return (int)new_fd;
}

#include "trust_bridge_ipc.h"
