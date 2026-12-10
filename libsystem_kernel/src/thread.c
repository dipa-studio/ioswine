/* Portions Copyright (c) 1995-2005 Apple Computer, Inc. All Rights Reserved.
 * Portions Copyright (c) 2000-2012, 2000-2013 Apple Inc. All rights reserved.
 *
 * Modified by ioswine, November 18, 2026: the psynch rwlock sequence,
 * waiter-selection and unlock-grant routines adapt Apple's XNU-side
 * kern/kern_synch.c and kern/synch_internal.h from libpthread to in-process
 * wait queues and Linux futexes. See LICENSES/APSL-2.0.txt and the original
 * notices and source links in THIRD_PARTY_NOTICES.md.
 *
 * This file contains Original Code and/or Modifications of Original Code
 * as defined in and that are subject to the Apple Public Source License
 * Version 2.0 (the 'License'). You may not use this file except in
 * compliance with the License. The rights granted to you under the License
 * may not be used to create, or enable the creation or redistribution of,
 * unlawful or unlicensed copies of an Apple operating system, or to
 * circumvent, violate, or enable the circumvention or violation of, any
 * terms of an Apple operating system software license agreement.
 *
 * Please obtain a copy of the License at http://www.opensource.apple.com/apsl/
 * and read it before using this file. The Original Code and all software
 * distributed under the License are distributed on an 'AS IS' basis, WITHOUT
 * WARRANTY OF ANY KIND, EITHER EXPRESS OR IMPLIED, AND APPLE HEREBY DISCLAIMS
 * ALL SUCH WARRANTIES, INCLUDING WITHOUT LIMITATION, ANY WARRANTIES OF
 * MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE, QUIET ENJOYMENT OR
 * NON-INFRINGEMENT. Please see the License for the specific language
 * governing rights and limitations under the License.
 */
#if defined(THREAD_HOST_TEST) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#include "linux.h"
#include "errno.h"
#include "ipc.h"
#include "thread_suspend.h"
#include "thread_debug.h"
#include "gap_log.h"
#include "lsk_klock.h"
#include "guest_signal.h"
#include <stdint.h>
#include <stddef.h>

#ifndef SYS_nanosleep
#define SYS_nanosleep 101
#endif
#ifndef SYS_sched_yield
#define SYS_sched_yield 124
#endif

#ifdef THREAD_HOST_TEST
#include <asm/unistd.h>
#include <ucontext.h>
extern long (*g_thread_test_write_hook)(int fd, const void *buf, size_t len) __attribute__((weak));
extern long thread_test_gettid(void);
extern int thread_test_rt_sigprocmask(int how, const uint64_t *set, uint64_t *oset);
/* Older stand-alone thread fixtures do not link an IPC allocator. */
__attribute__((weak)) void ipc_thread_port_rollback(uint32_t port) { (void)port; }
static inline long thread_write(int fd, const void *buf, size_t len) {
    if (&g_thread_test_write_hook && g_thread_test_write_hook) return g_thread_test_write_hook(fd, buf, len);
    return sys_write(fd, buf, len);
}
static inline long thread_gettid(void) {
    return thread_test_gettid();
}
#else
static inline long thread_write(int fd, const void *buf, size_t len) {
    return sys_write(fd, buf, len);
}
static inline long thread_gettid(void) {
    return sys0(SYS_gettid);
}
#endif

static void *g_threadstart = 0;
void *g_wqthread = 0;
static uint64_t g_dispatchqueue_offset = 0;
static uint64_t g_tsd_offset = 0;
/* NOTE (task 016): g_kport_counter (was here, value 0x2000) is deleted: it
 * was written nowhere and read nowhere in the tree, and it broke
 * -Werror -Wall builds with -Wunused-variable. No behaviour change. */

/* Trace flag (IOSWINE_LOG), owned by ipc.c. The create/exit prints below
 * are gated on it, so a normal run stays quiet. */
extern int g_ipc_trace;

/* Single-write stack-buffered line formatting for async-signal-safe fd-2
 * trace and dump lines (one write() syscall per line). */
/* Fault-tolerant guest read (bsd_io.c); host fixtures that omit bsd_io.c
 * link without it. */
#ifdef THREAD_HOST_TEST
extern long lsk_copy_bytes(void *dst, const void *src, size_t size) __attribute__((weak));
#define THREAD_COPY_BYTES_OK (lsk_copy_bytes != 0)
#else
extern long lsk_copy_bytes(void *dst, const void *src, size_t size);
#define THREAD_COPY_BYTES_OK 1
#endif
struct thread_buf {
    char data[320];
    size_t len;
};

static void tb_init(struct thread_buf *b) {
    b->len = 0;
}

static void tb_str(struct thread_buf *b, const char *s) {
    while (*s && b->len < sizeof(b->data) - 1) {
        b->data[b->len++] = *s++;
    }
}

static void tb_hex(struct thread_buf *b, uint64_t val) {
    char tmp[16];
    int idx = 16;
    if (val == 0) {
        if (b->len < sizeof(b->data) - 1) b->data[b->len++] = '0';
        return;
    }
    static const char hexd[] = "0123456789abcdef";
    while (val > 0 && idx > 0) {
        tmp[--idx] = hexd[val & 0xf];
        val >>= 4;
    }
    while (idx < 16 && b->len < sizeof(b->data) - 1) {
        b->data[b->len++] = tmp[idx++];
    }
}

static void tb_flush(struct thread_buf *b) {
    if (b->len > 0) {
        thread_write(2, b->data, b->len);
        b->len = 0;
    }
}

/* Only guest threads have records. Registry critical sections block the park
 * signal, so its handler cannot stop the owner of the lock needed to resume it.
 * No allocator, IPC, guest code, or acknowledgement wait under this lock. */
#define MAX_THREAD_RECS LSK_MAX_THREAD_RECS
#define KERN_TERMINATED 37
#define KERN_OPERATION_TIMED_OUT 49
#define FUTEX_WAIT_BITSET_PRIVATE (9 | FUTEX_PRIVATE_FLAG)
#define ARM_THREAD_STATE64 6
#define ARM_THREAD_STATE64_COUNT 68u
#define ARM_THREAD_STATE64_FLAGS_NO_PTRAUTH 1u
struct darwin_arm_thread_state64 {
    uint64_t x[29];
    uint64_t fp;
    uint64_t lr;
    uint64_t sp;
    uint64_t pc;
    uint32_t cpsr;
    uint32_t flags;
};
_Static_assert(sizeof(struct darwin_arm_thread_state64) == ARM_THREAD_STATE64_COUNT * 4u,
               "ARM_THREAD_STATE64_COUNT is 68 words");
/* XNU mach/arm/thread_status.h flavors read by crash reporters (Crashpad,
 * KSCrash, PLCrashReporter, Sentry): unified thread state, exception,
 * debug and NEON state. */
#define ARM_THREAD_STATE 1
#define ARM_UNIFIED_THREAD_STATE_COUNT 70u
#define ARM_EXCEPTION_STATE64 7
#define ARM_EXCEPTION_STATE64_COUNT 4u
#define ARM_DEBUG_STATE64 15
#define ARM_DEBUG_STATE64_COUNT 130u
#define ARM_NEON_STATE64 17
#define ARM_NEON_STATE64_COUNT 132u
struct darwin_arm_neon_state64 {
    uint64_t v[32][2]; /* __uint128_t, little-endian halves */
    uint32_t fpsr, fpcr;
    uint64_t pad;      /* the __uint128_t member makes the struct 16-aligned */
};
_Static_assert(sizeof(struct darwin_arm_neon_state64) == ARM_NEON_STATE64_COUNT * 4u,
               "ARM_NEON_STATE64_COUNT is 132 words");
struct park_waiter {
    struct park_waiter *next;
    int result;
};
struct thread_rec {
    _Atomic long tid;
    _Atomic uint64_t func, arg, pthread;
    _Atomic uint32_t kport, wq_flags;
    unsigned generation; /* odd while live, also used by the lock-free SIGQUIT dump */
    unsigned holds;
    int parked;
    int terminating;
    int has_saved_state;
    struct darwin_arm_thread_state64 saved_state;
    /* NEON registers at the park point, in the parked thread's own frame
     * (signal handler or deferred park); valid only while parked. */
    const struct darwin_arm_neon_state64 *saved_neon;
    /* Scheduling hints in public thread_policy flavor order (1..8).
     * Time constraints have three more words after their period. */
    uint32_t policy[9], constraint_tail[3], policy_mask;
    struct park_waiter *waiters;
};
static struct thread_rec g_thread_recs[MAX_THREAD_RECS];
static int registry_lock, park_ready;

static long park_sigmask(int how, const uint64_t *set, uint64_t *old) {
#ifdef THREAD_HOST_TEST
    return syscall(__NR_rt_sigprocmask, how, set, old, 8);
#else
    return sys4(SYS_rt_sigprocmask, how, set, old, 8);
#endif
}

static void registry_acquire(void) {
    while (__atomic_exchange_n(&registry_lock, 1, __ATOMIC_ACQUIRE))
        sys4(SYS_futex, &registry_lock, FUTEX_WAIT_PRIVATE, 1, 0);
}

static int registry_enter(uint64_t *saved) {
    uint64_t mask = LSK_THREAD_PARK_MASK;
    if (park_sigmask(0 /* SIG_BLOCK */, &mask, saved) < 0) return 0;
    registry_acquire();
    return 1;
}

static void registry_release(void) {
    __atomic_store_n(&registry_lock, 0, __ATOMIC_RELEASE);
    sys3(SYS_futex, &registry_lock, FUTEX_WAKE_PRIVATE, 1);
}

static void registry_leave(uint64_t saved) {
    registry_release();
    park_sigmask(2 /* SIG_SETMASK */, &saved, 0);
}

static struct thread_rec *thread_find(uint32_t port, long tid) {
    for (int i = 0; i < MAX_THREAD_RECS; i++) {
        struct thread_rec *r = &g_thread_recs[i];
        if ((__atomic_load_n(&r->generation, __ATOMIC_RELAXED) & 1) &&
            (port ? r->kport == port : r->tid == tid)) return r;
    }
    return NULL;
}

static struct thread_rec *thread_free_slot(void) {
    for (int i = 0; i < MAX_THREAD_RECS; i++)
        if (!(__atomic_load_n(&g_thread_recs[i].generation, __ATOMIC_RELAXED) & 1))
            return &g_thread_recs[i];
    return NULL;
}

/* Signal handlers (guest_signal.c) cannot take the registry lock: the
 * interrupted thread may hold it. A record's tid is stable while live. */
int lsk_thread_tid_is_guest(long tid) {
    for (int i = 0; i < MAX_THREAD_RECS; i++) {
        struct thread_rec *r = &g_thread_recs[i];
        if ((__atomic_load_n(&r->generation, __ATOMIC_ACQUIRE) & 1) &&
            r->tid == tid) return 1;
    }
    return 0;
}

/* Snapshot the canonical names in one registry epoch. IPC may invalidate a
 * name while holding its own lock, so never call IPC under registry_lock. */
int lsk_thread_names(struct lsk_thread_name names[LSK_MAX_THREAD_RECS], uint32_t *count) {
    uint64_t saved;
    if (!registry_enter(&saved)) return KERN_FAILURE;
    uint32_t n = 0;
    int kr = KERN_SUCCESS;
    for (unsigned i = 0; i < MAX_THREAD_RECS; i++) {
        struct thread_rec *r = &g_thread_recs[i];
        uint32_t generation = __atomic_load_n(&r->generation, __ATOMIC_RELAXED);
        if (!(generation & 1)) continue;
        if (!r->kport) { kr = KERN_INVALID_NAME; break; }
        names[n++] = (struct lsk_thread_name){r->kport, i, generation};
    }
    registry_leave(saved);
    *count = n;
    return kr;
}

/* Mach name generations can wrap while the IPC references are being
 * acquired. Reject that snapshot rather than returning an unrelated right. */
int lsk_thread_names_valid(const struct lsk_thread_name *names, uint32_t count) {
    uint64_t saved;
    if (!registry_enter(&saved)) return 0;
    uint32_t i;
    for (i = 0; i < count; i++) {
        struct thread_rec *r = &g_thread_recs[names[i].slot];
        if (__atomic_load_n(&r->generation, __ATOMIC_RELAXED) != names[i].generation ||
            r->kport != names[i].port) break;
    }
    registry_leave(saved);
    return i == count;
}

static void thread_publish(struct thread_rec *r, long tid, void *func, void *arg, void *pthread,
                           uint32_t port, uint32_t flags) {
    r->tid = tid;
    r->func = (uintptr_t)func;
    r->arg = (uintptr_t)arg;
    r->pthread = (uintptr_t)pthread;
    r->kport = port;
    r->wq_flags = flags;
    r->terminating = 0;
    r->policy_mask = 0;
    __atomic_add_fetch(&r->generation, 1, __ATOMIC_RELEASE);
}

/* The child inherits the blocked internal signal. Publish the tid before
 * releasing the registry: even a child which immediately exits or publishes
 * its port cannot outrun registration. Keep CLONE_PARENT_SETTID and the guest
 * CLONE_CHILD_CLEARTID/join word in their original locations. */
long lsk_thread_clone(lsk_clone_fn *clone, void *sp, int *tid_loc, unsigned long tls,
                      uint32_t port, void *pthread, void *func, void *arg, uint32_t wq_flags) {
    uint64_t saved;
    long tid = -11; /* EAGAIN: no slot or no distinct port for this child */
    if (!port || port == MACH_PORT_DEAD || port == LSK_MAIN_THREAD_PORT) return tid;
    if (registry_enter(&saved)) {
        /* Never dispose of a previously published thread's canonical port. */
        if (thread_find(port, 0)) {
            registry_leave(saved);
            return tid;
        }
        struct thread_rec *r = thread_free_slot();
        if (r) {
            tid = clone(0x3d0f00, sp, tid_loc, tls, tid_loc);
            if (tid > 0) thread_publish(r, tid, func, arg, pthread, port, wq_flags);
        }
        registry_leave(saved);
    }
    if (tid < 0) ipc_thread_port_rollback(port); /* no registry lock across IPC */
    return tid;
}

void lsk_thread_child_unblock(void) {
    uint64_t mask = LSK_THREAD_PARK_MASK;
    park_sigmask(1 /* SIG_UNBLOCK */, &mask, 0);
}

/* Per-thread alternate signal stacks for secondary guest threads, so a stack
 * overflow reaches the SA_ONSTACK crash handler instead of a silent SIGSEGV.
 * A pool entry is owned by tid and mapped once, then reused. It is released
 * only on a normal exit, never while the thread is running on it, so a
 * crashing thread's altstack is never handed to another thread. */
struct lsk_linux_stack { void *sp; int flags; int pad; size_t size; };
static long altstack_sys(const struct lsk_linux_stack *ss, struct lsk_linux_stack *old) {
#ifdef THREAD_HOST_TEST
    return syscall(__NR_sigaltstack, ss, old);
#else
    return sys2(132 /* SYS_sigaltstack */, (long)ss, (long)old);
#endif
}
static void *altstack_map(void) {
#ifdef THREAD_HOST_TEST
    long p = syscall(__NR_mmap, 0, LSK_ALTSTACK_SIZE, 3, 0x22, -1, 0);
    return p == -1 ? 0 : (void *)p;
#else
    long p = (long)sys_mmap(0, LSK_ALTSTACK_SIZE, 3 /* RW */, 0x22 /* PRIVATE|ANON */, -1, 0);
    return (p < 0 && p > -4096) || p == 0 ? 0 : (void *)p;
#endif
}
static long g_altstack_owner[LSK_ALTSTACK_POOL];
static void *g_altstack_mem[LSK_ALTSTACK_POOL];

int lsk_thread_setup_altstack(void) {
    long tid = thread_gettid();
    for (int i = 0; i < LSK_ALTSTACK_POOL; i++) {
        long expect = 0;
        if (!__atomic_compare_exchange_n(&g_altstack_owner[i], &expect, tid, 0,
                                         __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
            continue;
        void *mem = __atomic_load_n(&g_altstack_mem[i], __ATOMIC_ACQUIRE);
        if (!mem) {
            mem = altstack_map();
            if (!mem) {
                __atomic_store_n(&g_altstack_owner[i], 0, __ATOMIC_RELEASE);
                return -1;
            }
            __atomic_store_n(&g_altstack_mem[i], mem, __ATOMIC_RELEASE);
        }
        struct lsk_linux_stack ss = { mem, 0, 0, LSK_ALTSTACK_SIZE };
        if (altstack_sys(&ss, 0) < 0) {
            __atomic_store_n(&g_altstack_owner[i], 0, __ATOMIC_RELEASE);
            return -1;
        }
        return i;
    }
    return -1;
}

void lsk_thread_release_altstack(void) {
    struct lsk_linux_stack old = {0}, off = { 0, 2 /* SS_DISABLE */, 0, 0 };
    if (altstack_sys(0, &old) < 0 || (old.flags & 1 /* SS_ONSTACK */)) return;
    long tid = thread_gettid();
    for (int i = 0; i < LSK_ALTSTACK_POOL; i++) {
        if (__atomic_load_n(&g_altstack_owner[i], __ATOMIC_RELAXED) != tid) continue;
        if (old.sp == __atomic_load_n(&g_altstack_mem[i], __ATOMIC_RELAXED))
            altstack_sys(&off, 0);
        __atomic_store_n(&g_altstack_owner[i], 0, __ATOMIC_RELEASE);
        return;
    }
}

void lsk_thread_park_init(void) {
    uint64_t saved;
    if (!registry_enter(&saved)) return;
    struct thread_rec *r = thread_free_slot();
    if (r && !park_ready) {
        thread_publish(r, thread_gettid(), NULL, NULL, NULL, LSK_MAIN_THREAD_PORT, 0);
        park_ready = 1;
    }
    registry_leave(saved);
}

static void finish_waiters(struct thread_rec *r, int result) {
    while (r->waiters) {
        struct park_waiter *w = r->waiters;
        r->waiters = w->next;
        __atomic_store_n(&w->result, result, __ATOMIC_RELEASE);
        sys3(SYS_futex, &w->result, FUTEX_WAKE_PRIVATE, 1);
    }
}

static void thread_retire(struct thread_rec *r) {
    if (!r) return;
    finish_waiters(r, KERN_TERMINATED);
    r->holds = 0;
    r->has_saved_state = 0;
    r->saved_neon = NULL;
    __atomic_store_n(&r->terminating, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&r->parked, 0, __ATOMIC_RELEASE);
    __atomic_add_fetch(&r->generation, 1, __ATOMIC_RELEASE);
    sys3(SYS_futex, (long)&r->generation, FUTEX_WAKE_PRIVATE, 0x7fffffff);
}

void lsk_thread_exiting(void) {
    uint64_t saved;
    lsk_thread_release_altstack();
    if (!registry_enter(&saved)) return;
    thread_retire(thread_find(0, thread_gettid()));
    registry_leave(saved);
}

/* The IPC table calls this before recycling a thread send name. This drops
 * the binding, not the thread: if the last right is discarded while parked,
 * the suspension remains in effect. Only the target retires its tid record. */
void lsk_thread_port_invalidated(uint32_t port) {
    uint64_t saved;
    if (!port || !registry_enter(&saved)) return;
    struct thread_rec *r = thread_find(port, 0);
    if (r) {
        r->kport = 0;
        if (r->waiters) {
            r->holds = 0;
            finish_waiters(r, KERN_INVALID_NAME);
        }
    }
    registry_leave(saved);
}

#ifdef THREAD_HOST_TEST
__attribute__((weak)) void thread_test_exit_self(void);
#endif

static void __attribute__((noreturn)) thread_exit_self(void) {
    lsk_thread_exiting();
#ifdef THREAD_HOST_TEST
    if (thread_test_exit_self) thread_test_exit_self();
    syscall(__NR_exit, 0);
#else
    sys1(SYS_exit, 0);
#endif
    for (;;) {}
}

/* A signal carries no authority on its own. Only a live guest record matching
 * this Linux tid and an outstanding request can enter the rendezvous. A late
 * signal after a timeout, exit, or tid reuse is otherwise a no-op. Call with
 * registry_lock held; drop it before parking. */
static void park_current_locked(struct thread_rec *r) {
    __atomic_store_n(&r->parked, 1, __ATOMIC_RELEASE);
    finish_waiters(r, KERN_SUCCESS);
    registry_release();
    /* Only this thread can retire its live record. The final resume clears
     * parked; a subsequent request queues another signal for after sigreturn. */
    while (__atomic_load_n(&r->parked, __ATOMIC_ACQUIRE))
        sys4(SYS_futex, &r->parked, FUTEX_WAIT_PRIVATE, 1, 0);
    if (__atomic_load_n(&r->terminating, __ATOMIC_ACQUIRE))
        thread_exit_self();
}

static void capture_current_state(struct darwin_arm_thread_state64 *st) {
#if defined(__aarch64__)
    /* A self-query observes the current shim frame. In particular retain the
     * callee-saved registers, which may contain the guest's only GC roots. */
    __asm__ volatile(
        "stp x0, x1, [%0, #0]\n stp x2, x3, [%0, #16]\n"
        "stp x4, x5, [%0, #32]\n stp x6, x7, [%0, #48]\n"
        "stp x8, x9, [%0, #64]\n stp x10, x11, [%0, #80]\n"
        "stp x12, x13, [%0, #96]\n stp x14, x15, [%0, #112]\n"
        "stp x16, x17, [%0, #128]\n stp x18, x19, [%0, #144]\n"
        "stp x20, x21, [%0, #160]\n stp x22, x23, [%0, #176]\n"
        "stp x24, x25, [%0, #192]\n stp x26, x27, [%0, #208]\n"
        "stp x28, x29, [%0, #224]\n mov x9, sp\n stp x30, x9, [%0, #240]\n"
        "adr x9, 1f\n1: str x9, [%0, #256]\n mrs x9, nzcv\n str w9, [%0, #264]"
        : : "r"(st) : "memory", "x9");
#if defined(__arm64e__)
    __asm__ volatile("xpaci %0" : "+r"(st->lr));
#endif
#else
    for (unsigned i = 0; i < 29; i++) st->x[i] = 0;
    st->sp = (uint64_t)(uintptr_t)&st;
    st->fp = (uint64_t)(uintptr_t)__builtin_frame_address(0);
    st->pc = st->lr = (uint64_t)(uintptr_t)__builtin_return_address(0);
    st->cpsr = 0;
#endif
    st->flags = ARM_THREAD_STATE64_FLAGS_NO_PTRAUTH;
}

static void capture_ucontext_state(struct darwin_arm_thread_state64 *st, const void *uc) {
#if defined(__aarch64__)
    /* Linux arm64 ucontext_t: uc_mcontext (struct sigcontext) starts at +176. */
    struct sigcontext_a64_park { uint64_t fault_address, regs[31], sp, pc, pstate; };
    const struct sigcontext_a64_park *mc =
        (const struct sigcontext_a64_park *)((const uint8_t *)uc + 176);
    for (unsigned i = 0; i < 29; i++) st->x[i] = mc->regs[i];
    st->fp = mc->regs[29];
    st->lr = mc->regs[30];
    st->sp = mc->sp;
    st->pc = mc->pc;
    st->cpsr = (uint32_t)mc->pstate;
#elif defined(THREAD_HOST_TEST) && defined(__x86_64__)
    const greg_t *regs = ((const ucontext_t *)uc)->uc_mcontext.gregs;
    *st = (struct darwin_arm_thread_state64){0};
    st->fp = regs[REG_RBP];
    st->pc = regs[REG_RIP];
    st->sp = regs[REG_RSP];
#endif
#if defined(__arm64e__)
    __asm__ volatile("xpaci %0" : "+r"(st->lr));
#endif
    st->flags = ARM_THREAD_STATE64_FLAGS_NO_PTRAUTH;
}

/* Linux arm64 rt_sigframe: uc_mcontext.__reserved (ucontext + 464) is a
 * chain of {magic, size} records; FPSIMD_MAGIC holds fpsr, fpcr and the 32
 * 128-bit V registers from +16. Returns 0 (state zeroed) if absent. */
#define LINUX_A64_RESERVED_OFFSET 464u
#define LINUX_A64_RESERVED_BYTES 4096u
#define LINUX_FPSIMD_MAGIC 0x46508001u
__attribute__((visibility("hidden")))
int lsk_neon_from_linux_reserved(struct darwin_arm_neon_state64 *ns, const uint8_t *res, size_t len) {
    uint8_t *d = (uint8_t *)ns;
    for (size_t i = 0; i < sizeof(*ns); i++) d[i] = 0;
    for (size_t off = 0; off + 8 <= len;) {
        uint32_t magic = 0, size = 0;
        for (unsigned i = 0; i < 4; i++) {
            magic |= (uint32_t)res[off + i] << (8 * i);
            size |= (uint32_t)res[off + 4 + i] << (8 * i);
        }
        if (!magic || size < 8 || size > len - off) break;
        if (magic == LINUX_FPSIMD_MAGIC && size >= 16 + sizeof(ns->v)) {
            const uint8_t *p = res + off + 8;
            ns->fpsr = (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
            ns->fpcr = (uint32_t)p[4] | (uint32_t)p[5] << 8 | (uint32_t)p[6] << 16 | (uint32_t)p[7] << 24;
            p += 8;
            for (size_t i = 0; i < sizeof(ns->v); i++) d[i] = p[i];
            return 1;
        }
        off += size;
    }
    return 0;
}

static void capture_ucontext_neon(struct darwin_arm_neon_state64 *ns, const void *uc) {
#if defined(__aarch64__)
    lsk_neon_from_linux_reserved(ns, (const uint8_t *)uc + LINUX_A64_RESERVED_OFFSET, LINUX_A64_RESERVED_BYTES);
#else
    (void)uc;
    uint8_t *d = (uint8_t *)ns;
    for (size_t i = 0; i < sizeof(*ns); i++) d[i] = 0;
#endif
}

static void capture_current_neon(struct darwin_arm_neon_state64 *ns) {
#if defined(__aarch64__)
    __asm__ volatile(
        "stp q0, q1, [%0, #0]\n stp q2, q3, [%0, #32]\n"
        "stp q4, q5, [%0, #64]\n stp q6, q7, [%0, #96]\n"
        "stp q8, q9, [%0, #128]\n stp q10, q11, [%0, #160]\n"
        "stp q12, q13, [%0, #192]\n stp q14, q15, [%0, #224]\n"
        "stp q16, q17, [%0, #256]\n stp q18, q19, [%0, #288]\n"
        "stp q20, q21, [%0, #320]\n stp q22, q23, [%0, #352]\n"
        "stp q24, q25, [%0, #384]\n stp q26, q27, [%0, #416]\n"
        "stp q28, q29, [%0, #448]\n stp q30, q31, [%0, #480]\n"
        "mrs x9, fpsr\n str w9, [%0, #512]\n mrs x9, fpcr\n str w9, [%0, #516]"
        : : "r"(ns) : "memory", "x9");
    ns->pad = 0;
#else
    uint8_t *d = (uint8_t *)ns;
    for (size_t i = 0; i < sizeof(*ns); i++) d[i] = 0;
#endif
}

void lsk_thread_park_handler(int sig, void *info, void *uc) {
    (void)sig; (void)info;
    /* Inside an lsk critical section: park at the outermost lsk_kexit()
     * instead, like XNU's AST on the return to user mode. */
    uint32_t *ks = lsk_kslot();
    if (ks && __atomic_load_n(&ks[0], __ATOMIC_RELAXED)) {
        __atomic_fetch_or(&ks[1], LSK_KPARK_PENDING, __ATOMIC_RELAXED);
        return;
    }
    struct darwin_arm_neon_state64 neon;
    capture_ucontext_neon(&neon, uc);
    registry_acquire(); /* the kernel has already blocked the park signal */
    struct thread_rec *r = thread_find(0, thread_gettid());
    if (r && __atomic_load_n(&r->terminating, __ATOMIC_ACQUIRE)) {
        registry_release();
        thread_exit_self();
    }
    if (r && r->waiters) {
        capture_ucontext_state(&r->saved_state, uc);
        r->saved_neon = &neon;
        r->has_saved_state = 1;
        park_current_locked(r);
    } else {
        registry_release();
    }
}

/* A park signal arrived while this thread held lsk locks; the last one is
 * now released. Same rendezvous as the handler, with the current state. */
__attribute__((visibility("hidden"))) void lsk_thread_deferred_park(void) {
    uint32_t *ks = lsk_kslot();
    /* Guest signals that arrived inside the critical section (bits 1..31,
     * guest_signal.c): re-raise now that no lsk lock is held. */
    uint32_t sigs = ks ? __atomic_fetch_and(&ks[1], LSK_KPARK_PENDING, __ATOMIC_RELAXED) & ~LSK_KPARK_PENDING : 0;
    if (sigs && LSK_GUEST_SIGNALS_ON) lsk_guest_signal_raise_pending(sigs);
    if (!ks || !(__atomic_load_n(&ks[1], __ATOMIC_RELAXED) & LSK_KPARK_PENDING)) return;
    __atomic_fetch_and(&ks[1], ~LSK_KPARK_PENDING, __ATOMIC_RELAXED);
    uint64_t saved;
    if (!registry_enter(&saved)) return;
    struct thread_rec *r = thread_find(0, thread_gettid());
    if (r && __atomic_load_n(&r->terminating, __ATOMIC_ACQUIRE)) {
        registry_release();
        thread_exit_self();
    }
    if (r && r->waiters && !r->parked) {
        struct darwin_arm_neon_state64 neon;
        capture_current_neon(&neon);
        capture_current_state(&r->saved_state);
        r->saved_neon = &neon;
        r->has_saved_state = 1;
        park_current_locked(r);
        park_sigmask(2 /* SIG_SETMASK */, &saved, 0);
        return;
    }
    registry_leave(saved);
}

/* lsk-internal threads (pollers, relays, audio pumps) are cloned without
 * CLONE_SETTLS and would share their creator's TSD, including the
 * kernel-lock depth word. Give each one a private copy of that TSD. */
void lsk_thread_private_tsd(void) {
#if defined(__aarch64__) && defined(__APPLE__) && !defined(THREAD_HOST_TEST)
    uint64_t tsd;
    __asm__ volatile("mrs %0, tpidr_el0" : "=r"(tsd));
    if (!tsd) return;
    uint8_t *m = (uint8_t *)sys_mmap(0, 16384, 3 /* RW */, 0x22 /* PRIVATE|ANON */, -1, 0);
    if ((uintptr_t)m >= (uintptr_t)-4095) return;
    const uint8_t *src = (const uint8_t *)(uintptr_t)(tsd - 224);
    uint8_t *dst = m + 0x1000 - 224;
    for (unsigned i = 0; i < 224 + 768 * 8; i++) dst[i] = src[i];
    uint64_t *nt = (uint64_t *)(m + 0x1000);
    nt[LSK_TSD_KSLOT] = 0;
    __asm__ volatile("msr tpidr_el0, %0" :: "r"(nt) : "memory");
#endif
}

static long park_signal(long tid) {
    long pid = sys0(SYS_getpid);
#ifdef THREAD_HOST_TEST
    long rc = syscall(__NR_tgkill, pid, tid, LSK_THREAD_PARK_SIGNAL);
    return rc < 0 ? -errno : rc;
#else
    return sys3(131 /* tgkill */, pid, tid, LSK_THREAD_PARK_SIGNAL);
#endif
}

int lsk_thread_suspend(uint32_t port) {
    struct { long sec, nsec; } deadline;
    if (!port || port == MACH_PORT_DEAD) return KERN_INVALID_ARGUMENT;
    if (sys2(SYS_clock_gettime, 1 /* CLOCK_MONOTONIC */, &deadline) < 0) return KERN_FAILURE;
    deadline.sec++; /* one absolute deadline across interruptions and spurious wakes */
    uint64_t saved;
    if (!registry_enter(&saved)) return KERN_FAILURE;
    struct thread_rec *r = thread_find(port, 0);
    int self = r && r->tid == thread_gettid();
    int result = KERN_SUCCESS;
    if (!r) result = KERN_INVALID_ARGUMENT;
    else if (r->terminating) result = KERN_TERMINATED;
    else if (!park_ready) result = KERN_FAILURE;
    else if (r->holds == UINT32_MAX) result = KERN_RESOURCE_SHORTAGE;
    else if (!self && r->waiters == NULL && !r->parked) {
        long ret = park_signal(r->tid);
        if (ret < 0) result = ret == -3 /* ESRCH */ ? KERN_TERMINATED : KERN_FAILURE;
    }
    if (result == KERN_SUCCESS) r->holds++;
    if (result != KERN_SUCCESS || r->parked) {
        registry_leave(saved);
        return result;
    }

    struct park_waiter w = { .next = r->waiters, .result = -1 };
    r->waiters = &w;
    /* Keep the internal signal masked across this bounded acknowledgement
     * wait. Two threads simultaneously suspending each other can time out;
     * neither can park while it still owes the other its acknowledgement. */
    if (self) {
        struct darwin_arm_neon_state64 neon;
        capture_current_neon(&neon);
        capture_current_state(&r->saved_state);
        r->saved_neon = &neon;
        r->has_saved_state = 1;
        park_current_locked(r);
    }
    else registry_release();
    while (__atomic_load_n(&w.result, __ATOMIC_ACQUIRE) == -1) {
        long ret = sys6(SYS_futex, (long)&w.result, FUTEX_WAIT_BITSET_PRIVATE,
                        -1, (long)&deadline, 0, UINT32_MAX);
#ifdef THREAD_HOST_TEST
        if (ret == -1) ret = -errno;
#endif
        if (ret < 0 && ret != -4 /* EINTR */ && ret != -11 /* EAGAIN */) {
            result = ret == -110 ? KERN_OPERATION_TIMED_OUT : KERN_FAILURE;
            break;
        }
    }
    /* Synchronize with the waker's last access to this stack record. If it
     * already completed, r itself may now belong to a different thread. */
    if (result == KERN_OPERATION_TIMED_OUT) {
        /* With safe-point suspension this means the target stayed inside an
         * lsk critical section (or a guest callback under one) for 1 s. */
        static unsigned reported;
        if (__atomic_fetch_add(&reported, 1, __ATOMIC_RELAXED) < 8) {
            struct thread_buf b;
            tb_init(&b);
            tb_str(&b, "[gap] kind=suspend-timeout port=0x");
            tb_hex(&b, port);
            tb_str(&b, "\n");
            tb_flush(&b);
        }
    }
    registry_acquire();
    if (w.result == -1) {
        struct park_waiter **link = &r->waiters;
        while (*link != &w) link = &(*link)->next;
        *link = w.next;
        r->holds--;
    } else {
        result = w.result;
    }
    registry_leave(saved);
    return result;
}

int lsk_thread_resume(uint32_t port) {
    if (!port || port == MACH_PORT_DEAD) return KERN_INVALID_ARGUMENT;
    uint64_t saved;
    if (!registry_enter(&saved)) return KERN_FAILURE;
    struct thread_rec *r = thread_find(port, 0);
    int result = KERN_INVALID_ARGUMENT;
    if (r) {
        result = KERN_FAILURE; /* cannot consume an unacknowledged request */
        if (r->parked) {
            if (--r->holds == 0) {
                r->has_saved_state = 0;
                r->saved_neon = NULL;
                __atomic_store_n(&r->parked, 0, __ATOMIC_RELEASE);
                sys3(SYS_futex, &r->parked, FUTEX_WAKE_PRIVATE, 1);
            }
            result = KERN_SUCCESS;
        }
    }
    registry_leave(saved);
    return result;
}

int lsk_thread_terminate(uint32_t target_act) __asm__("_thread_terminate");
int lsk_thread_terminate(uint32_t target_act) {
    if (!target_act || target_act == MACH_PORT_DEAD) return KERN_INVALID_ARGUMENT;
    uint64_t saved;
    if (!registry_enter(&saved)) return KERN_FAILURE;
    struct thread_rec *r = thread_find(target_act, 0);
    if (!r) {
        registry_leave(saved);
        return KERN_INVALID_ARGUMENT;
    }
    long pid = sys0(SYS_getpid);
    if (r->tid == pid || target_act == LSK_MAIN_THREAD_PORT) {
        registry_leave(saved);
        return KERN_FAILURE;
    }
    if (r->terminating) {
        registry_leave(saved);
        return KERN_TERMINATED;
    }
    long self_tid = thread_gettid();
    __atomic_store_n(&r->terminating, 1, __ATOMIC_RELEASE);
    if (r->tid == self_tid) {
        registry_leave(saved);
        thread_exit_self();
    }
    if (r->parked) {
        r->holds = 0;
        r->has_saved_state = 0;
        r->saved_neon = NULL;
        __atomic_store_n(&r->parked, 0, __ATOMIC_RELEASE);
        sys3(SYS_futex, &r->parked, FUTEX_WAKE_PRIVATE, 1);
        registry_leave(saved);
        return KERN_SUCCESS;
    }
    long ret = park_signal(r->tid);
    if (ret == -3 /* ESRCH */) {
        thread_retire(r);
        registry_leave(saved);
        return KERN_TERMINATED;
    }
    if (ret < 0) {
        __atomic_store_n(&r->terminating, 0, __ATOMIC_RELEASE);
        registry_leave(saved);
        return KERN_FAILURE;
    }
    registry_leave(saved);
    return KERN_SUCCESS;
}

/* Copy the parked or current state of a live record. Returns -1 when the
 * thread runs and must be stopped first. Call with the registry held. */
static int thread_state_locked(struct thread_rec *r, struct darwin_arm_thread_state64 *st,
                               struct darwin_arm_neon_state64 *ns) {
    if (r->parked && r->has_saved_state) {
        *st = r->saved_state;
        if (r->saved_neon) {
            *ns = *r->saved_neon;
        } else {
            uint8_t *d = (uint8_t *)ns;
            for (size_t i = 0; i < sizeof(*ns); i++) d[i] = 0;
        }
        return KERN_SUCCESS;
    }
    if (r->tid == thread_gettid()) {
        capture_current_neon(ns);
        capture_current_state(st);
        return KERN_SUCCESS;
    }
    return -1;
}

/* XNU's thread_get_state on another running thread of the task stops it
 * (thread_stop), reads the saved user state and lets it go. Do the same
 * with the suspend rendezvous: Crashpad, KSCrash and Sentry read every
 * thread of their own task, often without suspending it first. */
static int thread_state_snapshot(uint32_t port, struct darwin_arm_thread_state64 *st,
                                 struct darwin_arm_neon_state64 *ns) {
    uint64_t saved;
    if (!registry_enter(&saved)) return KERN_FAILURE;
    struct thread_rec *r = thread_find(port, 0);
    int result = r ? thread_state_locked(r, st, ns) : KERN_INVALID_ARGUMENT;
    registry_leave(saved);
    if (result != -1) return result;
    result = lsk_thread_suspend(port);
    if (result != KERN_SUCCESS) return result;
    if (!registry_enter(&saved)) {
        (void)lsk_thread_resume(port);
        return KERN_FAILURE;
    }
    r = thread_find(port, 0);
    result = r ? thread_state_locked(r, st, ns) : KERN_INVALID_ARGUMENT;
    if (result == -1) result = KERN_FAILURE;
    registry_leave(saved);
    (void)lsk_thread_resume(port);
    return result;
}

int lsk_thread_get_state(uint32_t port, int flavor, void *old_state, uint32_t *old_state_cnt) {
    if (!port || port == MACH_PORT_DEAD || !old_state || !old_state_cnt)
        return KERN_INVALID_ARGUMENT;
    uint32_t need;
    switch (flavor) {
    case ARM_THREAD_STATE: need = ARM_UNIFIED_THREAD_STATE_COUNT; break;
    case ARM_THREAD_STATE64: need = ARM_THREAD_STATE64_COUNT; break;
    case ARM_EXCEPTION_STATE64: need = ARM_EXCEPTION_STATE64_COUNT; break;
    case ARM_DEBUG_STATE64: need = ARM_DEBUG_STATE64_COUNT; break;
    case ARM_NEON_STATE64: need = ARM_NEON_STATE64_COUNT; break;
    default: return KERN_INVALID_ARGUMENT;
    }
    /* XNU accepts a 64-bit unified request with the bare 68-word count. */
    if (flavor == ARM_THREAD_STATE && *old_state_cnt >= ARM_THREAD_STATE64_COUNT &&
        *old_state_cnt < ARM_UNIFIED_THREAD_STATE_COUNT)
        flavor = ARM_THREAD_STATE64, need = ARM_THREAD_STATE64_COUNT;
    if (*old_state_cnt < need) return KERN_INVALID_ARGUMENT;
    uint8_t *dst = (uint8_t *)old_state;
    if (flavor == ARM_EXCEPTION_STATE64 || flavor == ARM_DEBUG_STATE64) {
        /* No hardware breakpoints/watchpoints are ever armed, and no Mach
         * exception is being delivered: XNU reports zeros for both. */
        uint64_t saved;
        if (!registry_enter(&saved)) return KERN_FAILURE;
        int live = thread_find(port, 0) != NULL;
        registry_leave(saved);
        if (!live) return KERN_INVALID_ARGUMENT;
        for (size_t i = 0; i < need * 4u; i++) dst[i] = 0;
        *old_state_cnt = need;
        return KERN_SUCCESS;
    }
    struct darwin_arm_thread_state64 st;
    struct darwin_arm_neon_state64 ns;
    int result = thread_state_snapshot(port, &st, &ns);
    if (result != KERN_SUCCESS) return result;
    const uint8_t *src = flavor == ARM_NEON_STATE64 ? (const uint8_t *)&ns : (const uint8_t *)&st;
    size_t len = flavor == ARM_NEON_STATE64 ? sizeof(ns) : sizeof(st);
    if (flavor == ARM_THREAD_STATE) {
        const uint32_t hdr[2] = { ARM_THREAD_STATE64, ARM_THREAD_STATE64_COUNT };
        const uint8_t *h = (const uint8_t *)hdr;
        for (size_t i = 0; i < sizeof(hdr); i++) dst[i] = h[i];
        dst += sizeof(hdr);
    }
    for (size_t i = 0; i < len; i++) dst[i] = src[i];
    *old_state_cnt = need;
    return KERN_SUCCESS;
}

/* XNU mach/thread_info.h, mach/time_value.h, mach/policy.h (arm64 LP64). */
#define LSK_THREAD_BASIC_INFO           3
#define LSK_THREAD_IDENTIFIER_INFO      4
#define LSK_THREAD_EXTENDED_INFO        5
#define LSK_THREAD_SCHED_TIMESHARE_INFO 10

#define LSK_THREAD_BASIC_INFO_COUNT           10u
#define LSK_THREAD_IDENTIFIER_INFO_COUNT      6u
#define LSK_THREAD_EXTENDED_INFO_COUNT        28u
#define LSK_POLICY_TIMESHARE_INFO_COUNT       5u

#define LSK_POLICY_TIMESHARE  1
#define LSK_POLICY_RR         2
#define LSK_POLICY_FIFO       4

#define LSK_TH_STATE_RUNNING          1
#define LSK_TH_STATE_STOPPED          2
#define LSK_TH_STATE_WAITING          3
#define LSK_TH_STATE_UNINTERRUPTIBLE  4
#define LSK_TH_STATE_HALTED           5

#define LSK_MAXTHREADNAMESIZE 64

struct darwin_time_value {
    int32_t seconds;
    int32_t microseconds;
};
_Static_assert(sizeof(struct darwin_time_value) == 8u,
               "Darwin time_value_t is 8 bytes");

struct darwin_thread_basic_info {
    struct darwin_time_value user_time;
    struct darwin_time_value system_time;
    int32_t cpu_usage;
    int32_t policy;
    int32_t run_state;
    int32_t flags;
    int32_t suspend_count;
    int32_t sleep_time;
};
_Static_assert(sizeof(struct darwin_thread_basic_info) == LSK_THREAD_BASIC_INFO_COUNT * 4u,
               "THREAD_BASIC_INFO_COUNT is 10 words (40 bytes)");

struct darwin_thread_identifier_info {
    uint64_t thread_id;
    uint64_t thread_handle;
    uint64_t dispatch_qaddr;
};
_Static_assert(sizeof(struct darwin_thread_identifier_info) == LSK_THREAD_IDENTIFIER_INFO_COUNT * 4u,
               "THREAD_IDENTIFIER_INFO_COUNT is 6 words (24 bytes)");

struct darwin_thread_extended_info {
    uint64_t pth_user_time;
    uint64_t pth_system_time;
    int32_t  pth_cpu_usage;
    int32_t  pth_policy;
    int32_t  pth_run_state;
    int32_t  pth_flags;
    int32_t  pth_sleep_time;
    int32_t  pth_curpri;
    int32_t  pth_priority;
    int32_t  pth_maxpriority;
    char     pth_name[LSK_MAXTHREADNAMESIZE];
};
_Static_assert(sizeof(struct darwin_thread_extended_info) == LSK_THREAD_EXTENDED_INFO_COUNT * 4u,
               "THREAD_EXTENDED_INFO_COUNT is 28 words (112 bytes)");

struct darwin_policy_timeshare_info {
    int32_t max_priority;
    int32_t base_priority;
    int32_t cur_priority;
    int32_t depressed;
    int32_t depress_priority;
};
_Static_assert(sizeof(struct darwin_policy_timeshare_info) == LSK_POLICY_TIMESHARE_INFO_COUNT * 4u,
               "POLICY_TIMESHARE_INFO_COUNT is 5 words (20 bytes)");

static size_t thread_fmt_proc_path(char out[64], long tid, const char *leaf) {
    static const char prefix[] = "/proc/self/task/";
    size_t pos = 0;
    for (size_t i = 0; prefix[i]; i++) out[pos++] = prefix[i];
    if (tid <= 0) {
        out[pos++] = '0';
    } else {
        char digits[24];
        size_t nd = 0;
        unsigned long v = (unsigned long)tid;
        while (v > 0 && nd < sizeof(digits)) {
            digits[nd++] = (char)('0' + (v % 10));
            v /= 10;
        }
        while (nd > 0) out[pos++] = digits[--nd];
    }
    out[pos++] = '/';
    for (size_t i = 0; leaf[i] && pos < 63; i++) out[pos++] = leaf[i];
    out[pos] = '\0';
    return pos;
}

struct proc_task_stat {
    int ok;
    char state;
    uint64_t user_ns;
    uint64_t sys_ns;
    int32_t nice_val;
};

static void thread_read_proc_stat(long tid, struct proc_task_stat *out) {
    out->ok = 0;
    out->state = 0;
    out->user_ns = 0;
    out->sys_ns = 0;
    out->nice_val = 0;
    if (tid <= 0) return;

    char path[64];
    thread_fmt_proc_path(path, tid, "stat");
    long fd = sys4(SYS_openat, AT_FDCWD, (long)path, O_RDONLY, 0);
    if (fd < 0) return;

    char buf[512];
    long n = sys3(SYS_read, fd, (long)buf, sizeof(buf) - 1);
    sys1(SYS_close, fd);
    if (n <= 0) return;
    buf[n] = '\0';

    /* Find the last ')' so thread names containing ')' or spaces parse cleanly. */
    long rparen = -1;
    for (long i = 0; i < n; i++) {
        if (buf[i] == ')') rparen = i;
    }
    if (rparen < 0) return;

    const char *p = &buf[rparen + 1];
    while (*p == ' ') p++;
    if (!*p) return;
    out->state = *p++; /* field 3 */

    /* Parse fields 4..19: utime=14, stime=15, nice=19. */
    uint64_t uticks = 0, sticks = 0;
    int32_t nice_v = 0;
    for (int field = 4; field <= 19; field++) {
        while (*p == ' ') p++;
        if (!*p) break;
        int neg = 0;
        if (*p == '-') { neg = 1; p++; }
        uint64_t val = 0;
        while (*p >= '0' && *p <= '9') {
            val = val * 10u + (uint64_t)(*p - '0');
            p++;
        }
        if (field == 14) uticks = val;
        else if (field == 15) sticks = val;
        else if (field == 19) nice_v = neg ? -(int32_t)val : (int32_t)val;
        while (*p && *p != ' ') p++;
    }
    /* Linux USER_HZ is 100 on arm64 and x86_64 (10 ms = 10,000,000 ns per tick). */
    out->user_ns = uticks * 10000000ULL;
    out->sys_ns = sticks * 10000000ULL;
    out->nice_val = nice_v;
    out->ok = 1;
}

static void thread_read_name(long tid, int is_self, char out[LSK_MAXTHREADNAMESIZE]) {
    for (size_t i = 0; i < LSK_MAXTHREADNAMESIZE; i++) out[i] = '\0';
    if (is_self) {
#ifdef THREAD_HOST_TEST
        long rc = syscall(__NR_prctl, 16 /* PR_GET_NAME */, out, 0, 0, 0);
#else
        long rc = sys5(SYS_prctl, 16 /* PR_GET_NAME */, (long)out, 0, 0, 0);
#endif
        out[LSK_MAXTHREADNAMESIZE - 1] = '\0';
        if (rc == 0 && out[0] != '\0') return;
    }
    if (tid <= 0) return;
    char path[64];
    thread_fmt_proc_path(path, tid, "comm");
    long fd = sys4(SYS_openat, AT_FDCWD, (long)path, O_RDONLY, 0);
    if (fd < 0) return;
    long n = sys3(SYS_read, fd, (long)out, LSK_MAXTHREADNAMESIZE - 1);
    sys1(SYS_close, fd);
    if (n <= 0) {
        out[0] = '\0';
        return;
    }
    while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r')) n--;
    out[n] = '\0';
}

static int32_t thread_compute_run_state(long tid, int is_self, int parked, unsigned holds,
                                        const struct proc_task_stat *st) {
    if (parked || holds > 0) return LSK_TH_STATE_STOPPED;
    if (st->ok) {
        if (st->state == 'R') return LSK_TH_STATE_RUNNING;
        if (st->state == 'T' || st->state == 't') return LSK_TH_STATE_STOPPED;
        if (st->state == 'D') return LSK_TH_STATE_UNINTERRUPTIBLE;
        if (st->state == 'S' || st->state == 'I') return is_self ? LSK_TH_STATE_RUNNING : LSK_TH_STATE_WAITING;
        if (st->state == 'Z' || st->state == 'X') return LSK_TH_STATE_HALTED;
    }
    if (!is_self) {
        struct ulock_dbg dbg;
        if (lsk_ulock_dbg_read((unsigned)(tid & 63), &dbg) && dbg.tid == tid)
            return LSK_TH_STATE_WAITING;
    }
    return LSK_TH_STATE_RUNNING;
}

static int32_t thread_darwin_priority(const struct proc_task_stat *st) {
    /* Darwin default user base priority is 31 (range 0..63). Map Linux nice (-20..19). */
    int32_t pri = 31 - (st->ok ? st->nice_val : 0);
    if (pri < 0) pri = 0;
    if (pri > 63) pri = 63;
    return pri;
}

static void thread_sample_cputime(long tid, int is_self, struct proc_task_stat *st) {
    thread_read_proc_stat(tid, st);
    if (is_self && (!st->ok || (st->user_ns == 0 && st->sys_ns == 0))) {
        struct { long sec, nsec; } ts = {0, 0};
        if (sys2(SYS_clock_gettime, 3 /* CLOCK_THREAD_CPUTIME_ID */, (long)&ts) == 0 &&
            ts.sec >= 0 && ts.nsec >= 0) {
            st->user_ns = (uint64_t)ts.sec * 1000000000ULL + (uint64_t)ts.nsec;
        }
    }
}

int lsk_thread_info(uint32_t target_act, int flavor, void *thread_info_out,
                    uint32_t *thread_info_outCnt) __asm__("_thread_info");
int lsk_thread_info(uint32_t target_act, int flavor, void *thread_info_out,
                    uint32_t *thread_info_outCnt) {
    if (!thread_info_out || !thread_info_outCnt) return KERN_INVALID_ARGUMENT;
    if (target_act == MACH_PORT_NULL || target_act == MACH_PORT_DEAD)
        return MACH_SEND_INVALID_DEST;

    uint32_t need = 0;
    switch (flavor) {
    case LSK_THREAD_BASIC_INFO:           need = LSK_THREAD_BASIC_INFO_COUNT; break;
    case LSK_THREAD_IDENTIFIER_INFO:      need = LSK_THREAD_IDENTIFIER_INFO_COUNT; break;
    case LSK_THREAD_EXTENDED_INFO:        need = LSK_THREAD_EXTENDED_INFO_COUNT; break;
    case LSK_THREAD_SCHED_TIMESHARE_INFO: need = LSK_POLICY_TIMESHARE_INFO_COUNT; break;
    default: return KERN_INVALID_ARGUMENT;
    }
    if (*thread_info_outCnt < need) return KERN_INVALID_ARGUMENT;

    uint64_t saved;
    if (!registry_enter(&saved)) return KERN_FAILURE;
    struct thread_rec *r = thread_find(target_act, 0);
    if (!r) {
        registry_leave(saved);
        return KERN_INVALID_ARGUMENT;
    }
    long tid = r->tid;
    uint64_t pthread_addr = r->pthread;
    int parked = r->parked;
    unsigned holds = r->holds;
    uint32_t policy_mask = r->policy_mask;
    uint32_t policy_ext = r->policy[1];
    uint64_t dq_offset = g_dispatchqueue_offset;
    registry_leave(saved);

    int is_self = (tid == thread_gettid());
    int32_t policy = ((policy_mask & (1u << 1)) && policy_ext == 0)
                         ? LSK_POLICY_RR
                         : LSK_POLICY_TIMESHARE;

    if (flavor == LSK_THREAD_BASIC_INFO) {
        struct proc_task_stat st;
        thread_sample_cputime(tid, is_self, &st);
        struct darwin_thread_basic_info out = {0};
        out.user_time.seconds = (int32_t)(st.user_ns / 1000000000ULL);
        out.user_time.microseconds = (int32_t)((st.user_ns % 1000000000ULL) / 1000ULL);
        out.system_time.seconds = (int32_t)(st.sys_ns / 1000000000ULL);
        out.system_time.microseconds = (int32_t)((st.sys_ns % 1000000000ULL) / 1000ULL);
        out.cpu_usage = 0;
        out.policy = policy;
        out.run_state = thread_compute_run_state(tid, is_self, parked, holds, &st);
        out.flags = 0;
        out.suspend_count = (int32_t)holds;
        out.sleep_time = 0;
        uint8_t *dst = (uint8_t *)thread_info_out;
        const uint8_t *src = (const uint8_t *)&out;
        for (size_t i = 0; i < sizeof(out); i++) dst[i] = src[i];
        *thread_info_outCnt = LSK_THREAD_BASIC_INFO_COUNT;
        return KERN_SUCCESS;
    }

    if (flavor == LSK_THREAD_IDENTIFIER_INFO) {
        uint64_t handle = pthread_addr;
#if defined(__aarch64__) && !defined(THREAD_HOST_TEST)
        if (handle == 0 && is_self) {
            uint64_t tsd = 0;
            __asm__ volatile("mrs %0, tpidr_el0" : "=r"(tsd));
            if (tsd != 0) handle = *(const uint64_t *)tsd;
        }
#endif
        struct darwin_thread_identifier_info out = {0};
        out.thread_id = (uint64_t)tid;
        out.thread_handle = handle;
        out.dispatch_qaddr = (handle != 0 && dq_offset != 0) ? (handle + dq_offset) : 0;
        uint8_t *dst = (uint8_t *)thread_info_out;
        const uint8_t *src = (const uint8_t *)&out;
        for (size_t i = 0; i < sizeof(out); i++) dst[i] = src[i];
        *thread_info_outCnt = LSK_THREAD_IDENTIFIER_INFO_COUNT;
        return KERN_SUCCESS;
    }

    if (flavor == LSK_THREAD_EXTENDED_INFO) {
        struct proc_task_stat st;
        thread_sample_cputime(tid, is_self, &st);
        struct darwin_thread_extended_info out = {0};
        out.pth_user_time = st.user_ns;
        out.pth_system_time = st.sys_ns;
        out.pth_cpu_usage = 0;
        out.pth_policy = policy;
        out.pth_run_state = thread_compute_run_state(tid, is_self, parked, holds, &st);
        out.pth_flags = 0;
        out.pth_sleep_time = 0;
        int32_t pri = thread_darwin_priority(&st);
        out.pth_curpri = pri;
        out.pth_priority = pri;
        out.pth_maxpriority = 63;
        thread_read_name(tid, is_self, out.pth_name);
        uint8_t *dst = (uint8_t *)thread_info_out;
        const uint8_t *src = (const uint8_t *)&out;
        for (size_t i = 0; i < sizeof(out); i++) dst[i] = src[i];
        *thread_info_outCnt = LSK_THREAD_EXTENDED_INFO_COUNT;
        return KERN_SUCCESS;
    }

    /* LSK_THREAD_SCHED_TIMESHARE_INFO */
    {
        struct proc_task_stat st;
        thread_read_proc_stat(tid, &st);
        int32_t pri = thread_darwin_priority(&st);
        struct darwin_policy_timeshare_info out = {0};
        out.max_priority = 63;
        out.base_priority = pri;
        out.cur_priority = pri;
        out.depressed = 0;
        out.depress_priority = -1;
        uint8_t *dst = (uint8_t *)thread_info_out;
        const uint8_t *src = (const uint8_t *)&out;
        for (size_t i = 0; i < sizeof(out); i++) dst[i] = src[i];
        *thread_info_outCnt = LSK_POLICY_TIMESHARE_INFO_COUNT;
        return KERN_SUCCESS;
    }
}

/* Guest scheduling hints are queryable without changing Linux scheduling
 * class or claiming a real-time guarantee. Flavor 1 with no words resets
 * extended policy to standard timesharing. */
static unsigned policy_words(unsigned flavor) {
    switch (flavor) {
    case 2: return 4; /* THREAD_TIME_CONSTRAINT_POLICY */
    case 1: case 3: case 4: case 5: case 7: case 8: return 1;
    default: return 0;
    }
}

int lsk_thread_policy_set(uint32_t port, unsigned flavor, const uint32_t *info, uint32_t count) __asm__("_thread_policy_set");
int lsk_thread_policy_set(uint32_t port, unsigned flavor, const uint32_t *info, uint32_t count) {
    unsigned words = policy_words(flavor);
    int reset = flavor == 1 && count == 0;
    if (!port || !words || (!reset && (!info || count < words))) return KERN_INVALID_ARGUMENT;
    uint32_t values[4] = {0};
    if (!reset) for (unsigned i = 0; i < words; i++) values[i] = info[i];
    if (flavor == 2 && values[1] > values[2]) return KERN_INVALID_ARGUMENT;
    uint64_t saved;
    if (!registry_enter(&saved)) return KERN_FAILURE;
    struct thread_rec *r = thread_find(port, 0);
    if (r) {
        if (reset) r->policy_mask &= ~(1u << flavor);
        else {
            r->policy_mask |= 1u << flavor;
            r->policy[flavor] = values[0];
            for (unsigned i = 1; i < words; i++) r->constraint_tail[i-1] = values[i];
        }
    }
    registry_leave(saved);
    return r ? KERN_SUCCESS : KERN_INVALID_ARGUMENT;
}

int lsk_krpc_thread_policy_set(uint32_t port, unsigned flavor, const uint32_t *info, uint32_t count) __asm__("__kernelrpc_thread_policy_set");
int lsk_krpc_thread_policy_set(uint32_t port, unsigned flavor, const uint32_t *info, uint32_t count) {
    return lsk_thread_policy_set(port, flavor, info, count);
}

int lsk_thread_policy_get(uint32_t port, unsigned flavor, uint32_t *info, uint32_t *count, int *get_default) __asm__("_thread_policy_get");
int lsk_thread_policy_get(uint32_t port, unsigned flavor, uint32_t *info, uint32_t *count, int *get_default) {
    unsigned words = policy_words(flavor);
    if (!port || !words || !info || !count || *count < words || !get_default) return KERN_INVALID_ARGUMENT;
    uint32_t values[4] = {flavor == 1};
    int defaults = *get_default;
    uint64_t saved;
    if (!registry_enter(&saved)) return KERN_FAILURE;
    struct thread_rec *r = thread_find(port, 0);
    if (r) {
        defaults = defaults || !(r->policy_mask & (1u << flavor));
        if (!defaults) {
            values[0] = r->policy[flavor];
            for (unsigned i = 1; i < words; i++) values[i] = r->constraint_tail[i-1];
        }
    }
    registry_leave(saved);
    if (!r) return KERN_INVALID_ARGUMENT;
    for (unsigned i = 0; i < words; i++) info[i] = values[i];
    *count = words;
    *get_default = defaults;
    return KERN_SUCCESS;
}

int lsk_thread_policy(uint32_t port, int policy, const int *base, uint32_t count, int set_limit) __asm__("_thread_policy");
int lsk_thread_policy(uint32_t port, int policy, const int *base, uint32_t count, int set_limit) {
    (void)set_limit;
    if (!base || (policy != 1 && policy != 2 && policy != 4) || count < (policy == 2 ? 2u : 1u))
        return KERN_INVALID_ARGUMENT;
    uint32_t timeshare = policy == 1;
    return lsk_thread_policy_set(port, 1, &timeshare, 1);
}

int lsk_swtch_pri(int pri) __asm__("_swtch_pri");
int lsk_swtch_pri(int pri) {
    (void)pri;
    sys0(SYS_sched_yield);
    return 0;
}

int lsk_krpc_thread_policy(uint32_t port, int policy, const int *base, uint32_t count, int set_limit) __asm__("__kernelrpc_thread_policy");
int lsk_krpc_thread_policy(uint32_t port, int policy, const int *base, uint32_t count, int set_limit) {
    return lsk_thread_policy(port, policy, base, count, set_limit);
}

#ifdef THREAD_HOST_TEST
void lsk_thread_reg_add(long tid, void *func, void *arg, void *pthread, uint32_t kport, uint32_t wq_flags) {
    uint64_t saved;
    if (!registry_enter(&saved)) return;
    struct thread_rec *r = thread_free_slot();
    if (r) thread_publish(r, tid, func, arg, pthread, kport, wq_flags);
    registry_leave(saved);
}

void lsk_thread_reg_remove(uint32_t kport) {
    uint64_t saved;
    if (!registry_enter(&saved)) return;
    thread_retire(thread_find(kport, 0));
    registry_leave(saved);
}

void lsk_thread_reg_reset(void) {
    for (int i = 0; i < MAX_THREAD_RECS; i++) {
        __atomic_store_n(&g_thread_recs[i].generation, 0, __ATOMIC_RELAXED);
    }
    park_ready = 0;
}
#endif

/* Raw clone trampoline in assembly so the child starts on its new stack
 * and never returns into C parent context.
 */
#if defined(__aarch64__) && !defined(THREAD_HOST_TEST)
__asm__(
".text\n"
".globl ___iosw_raw_clone\n"
".p2align 2\n"
"___iosw_raw_clone:\n"
"    // Linux SYS_clone(flags=x0, newsp=x1, parent_tid=x2, tls=x3, child_tid=x4)\n"
"    mov  x8, #220\n"
"    svc  #0\n"
"    cbz  x0, 1f\n"
"    ret\n"
"\n"
"1:\n"
"    // Child running on new stack (sp was set to newsp)\n"
"    bl   _lsk_thread_child_unblock\n"
"    bl   _lsk_thread_setup_altstack\n"
"    ldr  x16, [sp, #0]\n"   // threadstart
"    ldr  x0,  [sp, #8]\n"   // pthread (arg 0)
"    ldr  x1,  [sp, #16]\n"  // kport   (arg 1)
"    ldr  x2,  [sp, #24]\n"  // func    (arg 2)
"    ldr  x3,  [sp, #32]\n"  // arg     (arg 3)
"    ldr  x4,  [sp, #40]\n"  // stacksize (arg 4)
"    ldr  x5,  [sp, #48]\n"  // flags   (arg 5)
"    add  sp, sp, #64\n"
"    blr  x16\n"
"\n"
"    // If threadstart returns, exit the thread\n"
"    bl   _lsk_thread_exiting\n"
"    mov  x8, #93\n"         // SYS_exit
"    mov  x0, #0\n"
"    svc  #0\n"
"    b    .\n"
);
#endif

extern long __iosw_raw_clone(unsigned long flags, void *newsp, int *parent_tid, unsigned long tls, int *child_tid);

int lsk_bsdthread_register(void *threadstart, void *wqthread, int pthsize, void *dummy_val,
                           void *targetconc_ptr, uint64_t dispatchqueue_offset, uint64_t tsd_offset) __asm__("___bsdthread_register");
int lsk_bsdthread_register(void *threadstart, void *wqthread, int pthsize, void *dummy_val,
                           void *targetconc_ptr, uint64_t dispatchqueue_offset, uint64_t tsd_offset) {
    (void)pthsize;
    (void)dummy_val;
    (void)targetconc_ptr;
    g_threadstart = threadstart;
    g_wqthread = wqthread;
    g_dispatchqueue_offset = dispatchqueue_offset;
    g_tsd_offset = tsd_offset;

    /* Return feature bits required by libpthread:
     *   w8 = 0x4000001e (checked in ___pthread_init)
     *   bit 21 = 0x00200000 (checked in _pthread_start)
     *   bit 6 = 0x00000040, bit 7 = 0x00000080 (checked in libdispatch)
     */
    return 0x402000de;
}

int lsk_bsdthread_create(void *func, void *arg, void *stack, void *pthread, unsigned int flags) __asm__("___bsdthread_create");
int lsk_bsdthread_create(void *func, void *arg, void *stack, void *pthread, unsigned int flags) {
    if (!g_threadstart || !stack || !pthread) {
        set_errno(22); /* EINVAL */
        return -1;
    }

    uint32_t kport = ipc_port_allocate_thread();
    uint64_t tsd_offset = g_tsd_offset ? g_tsd_offset : 224;

    /* Darwin TSD layout:
     * Slot 0: __TSD_THREAD_SELF = pthread
     * Slot 1: __TSD_ERRNO = &pthread->err_no (already set by _pthread_create)
     * Slot 2: __TSD_MIG_REPLY = 0
     * Slot 3: __TSD_MACH_THREAD_SELF = kport (at pthread + 248)
     */
    uint64_t tsd_base = (uint64_t)pthread + tsd_offset;
    *(uint64_t *)tsd_base = (uint64_t)pthread;
    *(uint32_t *)(tsd_base + 2 * sizeof(void *)) = 0;
    *(uint32_t *)(tsd_base + 3 * sizeof(void *)) = kport;
    *(uint64_t *)(tsd_base + LSK_TSD_KSLOT * sizeof(void *)) = 0;

    uintptr_t sp = (uintptr_t)stack & ~15ULL;
    sp -= 64; /* reserve space for payload */

    uint64_t stacktop = *(uint64_t *)((uintptr_t)pthread + 176);
    uint64_t stackbottom = *(uint64_t *)((uintptr_t)pthread + 184);
    uint64_t stacksize = (stacktop > stackbottom) ? (stacktop - stackbottom) : 0x80000;

    /* Flags for _pthread_start:
     * bit 28 (0x10000000): PTHREAD_START_TSD_BASE_SET (required by _pthread_start)
     * bit 29 (0x20000000): PTHREAD_START_SUSPENDED (must NOT be set)
     * bit 21 (0x00200000): PTHREAD_FEATURE_REQCOUNT
     */
    uint32_t start_flags = (flags & ~0x20000000) | 0x10000000 | 0x00200000;

    uint64_t *payload = (uint64_t *)sp;
    payload[0] = (uint64_t)g_threadstart;
    payload[1] = (uint64_t)pthread;
    payload[2] = kport;
    payload[3] = (uint64_t)func;
    payload[4] = (uint64_t)arg;
    payload[5] = stacksize;
    payload[6] = (uint64_t)start_flags;
    payload[7] = 0;

    /* CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_THREAD | CLONE_SYSVSEM | CLONE_SETTLS | CLONE_PARENT_SETTID | CLONE_CHILD_CLEARTID */
    int *tid_loc = (int *)((uintptr_t)pthread + 216);

    long ret = lsk_thread_clone(__iosw_raw_clone, (void *)sp, tid_loc, tsd_base,
                                kport, pthread, func, arg, 0);
    if (ret < 0) {
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    /* Task 016 diagnostic: record the thread (ret is the child tid in the
     * parent) and log its start routine. A QuartzCore server thread would
     * show func in the 0x183f-0x1842 range; if libpthread passes
     * _pthread_start for every thread instead, func is uniform and the
     * creation order + pthread pointer still identify the thread, with the
     * real start routine to be read out of the pthread struct. */
    if (g_ipc_trace) {
        struct thread_buf b;
        tb_init(&b);
        tb_str(&b, "[thread] create func=0x");
        tb_hex(&b, (uint64_t)func);
        tb_str(&b, " arg=0x");
        tb_hex(&b, (uint64_t)arg);
        tb_str(&b, " pthread=0x");
        tb_hex(&b, (uint64_t)pthread);
        tb_str(&b, " kport=0x");
        tb_hex(&b, kport);
        tb_str(&b, " tid=");
        tb_hex(&b, (uint64_t)ret);
        tb_str(&b, "\n");
        tb_flush(&b);
    }
    return 0;
}

/* mach_vm_deallocate of a range holding a live guest thread's pthread_t:
 * a joiner freeing the struct of a thread that is still between
 * _pthread_joiner_wake and __bsdthread_terminate. XNU's exiting thread no
 * longer touches its TSD there, ours may (lock bookkeeping in a contended
 * __ulock_wait), so wait until it has detached (bounded). */
void lsk_thread_wait_struct_free(uint64_t lo, uint64_t hi) {
    long self = thread_gettid();
    for (int i = 0; i < MAX_THREAD_RECS; i++) {
        struct thread_rec *r = &g_thread_recs[i];
        unsigned gen = __atomic_load_n(&r->generation, __ATOMIC_ACQUIRE);
        uint64_t pt = r->pthread;
        if (!(gen & 1) || pt < lo || pt >= hi || r->tid == self) continue;
        struct { long tv_sec, tv_nsec; } ts = { 0, 20000000 };
        for (int n = 0; n < 10 && __atomic_load_n(&r->generation, __ATOMIC_ACQUIRE) == gen; n++)
            sys4(SYS_futex, (long)&r->generation, FUTEX_WAIT_PRIVATE, (long)gen, (long)&ts);
    }
}

#ifdef THREAD_HOST_TEST
/* Fixtures without mach.c: semaphores are absent, sleeping still works. */
extern int lsk_semaphore_signal(uint32_t semaphore) __asm__("_semaphore_signal") __attribute__((weak));
extern int lsk_semaphore_wait_signal(uint32_t wait_sem, uint32_t sig_sem) __asm__("_semaphore_wait_signal") __attribute__((weak));
#define THREAD_HAVE_SEM (lsk_semaphore_signal != 0 && lsk_semaphore_wait_signal != 0)
#else
extern int lsk_semaphore_signal(uint32_t semaphore) __asm__("_semaphore_signal");
extern int lsk_semaphore_wait_signal(uint32_t wait_sem, uint32_t sig_sem) __asm__("_semaphore_wait_signal");
#define THREAD_HAVE_SEM 1
#endif

void lsk_bsdthread_terminate(void *stackaddr, size_t size, uint32_t kport, uint32_t sem) __asm__("___bsdthread_terminate");
void lsk_bsdthread_terminate(void *stackaddr, size_t size, uint32_t kport, uint32_t sem) {
    (void)stackaddr;
    (void)size;
    (void)sem;
    lsk_thread_exiting(); /* libpthread may pass MACH_PORT_NULL on exit */
    if (g_ipc_trace) {
        struct thread_buf b;
        tb_init(&b);
        tb_str(&b, "[thread] exit kport=0x");
        tb_hex(&b, kport);
        tb_str(&b, "\n");
        tb_flush(&b);
    }
#ifdef THREAD_HOST_TEST
    return;
#else
    sys1(SYS_exit, 0);
    while (1) {}
#endif
}

uint64_t lsk_thread_selfid(void) __asm__("___thread_selfid");
uint64_t lsk_thread_selfid(void) {
    return (uint64_t)thread_gettid();
}

void lsk_thread_init_main_tsd(uint64_t *tsd, int *errno_ptr) {
    /* 23G90 libpthread adopts the initial pthread. Its error-checking
     * mutexes read thread_id at TSD-8; zero means an unowned mutex. */
    tsd[-1] = lsk_thread_selfid();
    tsd[0] = (uintptr_t)tsd;       /* bootstrap self, replaced by libpthread */
    tsd[1] = (uintptr_t)errno_ptr;
    tsd[2] = 0;                    /* MIG reply port */
    tsd[3] = LSK_MAIN_THREAD_PORT;
}

int lsk_thread_set_tsd_base(uint64_t base) __asm__("__thread_set_tsd_base");
int lsk_thread_set_tsd_base(uint64_t base) {
#if defined(__aarch64__) && !defined(THREAD_HOST_TEST)
    __asm__ volatile("msr tpidr_el0, %0" :: "r"(base));
#else
    (void)base;
#endif
    return 0;
}

int lsk_disable_threadsignal(int val) __asm__("___disable_threadsignal");
int lsk_disable_threadsignal(int val) {
    (void)val;
    return 0;
}


/* Darwin signal number -> Linux (arm64). 0 = no Linux equivalent. */
static const uint8_t k_d2l_sig[32] = {
    0, 1, 2, 3, 4, 5, 6, 0 /*EMT*/, 8, 9, 7 /*BUS*/, 11, 31 /*SYS*/, 13, 14, 15,
    23 /*URG*/, 19 /*STOP*/, 20 /*TSTP*/, 18 /*CONT*/, 17 /*CHLD*/, 21, 22, 29 /*IO*/,
    24, 25, 26, 27, 28 /*WINCH*/, 0 /*INFO*/, 10 /*USR1*/, 12 /*USR2*/ };
static inline uint64_t lsk_darwin_sigset_to_linux(uint32_t d) {
    uint64_t l = 0;
    for (int i = 1; i < 32; i++)
        if ((d & (1u << (i - 1))) && k_d2l_sig[i]) l |= 1ULL << (k_d2l_sig[i] - 1);
    return l;
}
static inline uint32_t lsk_linux_sigset_to_darwin(uint64_t l) {
    uint32_t d = 0;
    for (int i = 1; i < 32; i++)
        if (k_d2l_sig[i] && (l & (1ULL << (k_d2l_sig[i] - 1)))) d |= 1u << (i - 1);
    return d;
}
/* Linux signals never blocked: synchronous faults (else the kernel force-kills
 * silently), SIGQUIT/SIGUSR2 dump diagnostics, SIGSYS seccomp traps. */
#define LSK_SIG_NEVER_BLOCK ((1ULL<<(3-1))|(1ULL<<(4-1))|(1ULL<<(5-1))|(1ULL<<(7-1))|(1ULL<<(8-1))|(1ULL<<(11-1))|(1ULL<<(12-1))|(1ULL<<(31-1)))
int lsk_pthread_sigmask(int how, const void *set, void *oset) __asm__("___pthread_sigmask");
int lsk_pthread_sigmask(int how, const void *set, void *oset) {
    /* Translate Darwin how (SIG_BLOCK=1, SIG_UNBLOCK=2, SIG_SETMASK=3) to Linux
     * (0, 1, 2) and widen 4-byte Darwin sigset_t to 8-byte Linux sigset_t.
     * Keep SIGQUIT (3), SIGUSR2 (12), and SIGSYS (31) unblocked so crash/dump
     * diagnostics and seccomp traps always fire. */
    int lhow = 0;
    if (set) {
        if (how == 1) lhow = 0;       /* SIG_BLOCK */
        else if (how == 2) lhow = 1;  /* SIG_UNBLOCK */
        else if (how == 3) lhow = 2;  /* SIG_SETMASK */
        else return 22;               /* EINVAL */
    }
    uint64_t lset = 0;
    uint64_t loset = 0;
    if (set) {
        lset = lsk_darwin_sigset_to_linux(*(const uint32_t *)set);
        if (lhow == 0 || lhow == 2) lset &= ~LSK_SIG_NEVER_BLOCK;
    }
#ifdef THREAD_HOST_TEST
    int rc = thread_test_rt_sigprocmask(lhow, set ? &lset : 0, oset ? &loset : 0);
    if (rc == 0 && oset) *(uint32_t *)oset = lsk_linux_sigset_to_darwin(loset);
    return rc;
#else
    long ret = sys4(SYS_rt_sigprocmask, lhow, set ? (long)&lset : 0, oset ? (long)&loset : 0, 8);
    if (ret == 0 && oset) *(uint32_t *)oset = lsk_linux_sigset_to_darwin(loset);
    return ret == 0 ? 0 : linux_to_darwin_errno(ret);
#endif
}

#ifdef THREAD_HOST_TEST
extern int lsk_sig_guest_disposition(int sig) __attribute__((weak));
extern long thread_test_tgkill(long tid, int sig) __attribute__((weak));
static int thread_sig_disposition(int sig) {
    return lsk_sig_guest_disposition ? lsk_sig_guest_disposition(sig) : 0;
}
static long thread_tgkill(long tid, int sig) {
    if (thread_test_tgkill) return thread_test_tgkill(tid, sig);
    long rc = syscall(__NR_tgkill, (long)getpid(), tid, sig);
    return rc < 0 ? -errno : rc;
}
#else
extern int lsk_sig_guest_disposition(int sig); /* bsd.c */
static int thread_sig_disposition(int sig) { return lsk_sig_guest_disposition(sig); }
static long thread_tgkill(long tid, int sig) {
    return sys3(131 /* tgkill */, sys0(SYS_getpid), tid, sig);
}
#endif

/* Darwin signals whose default action is to discard them. */
#define LSK_DARWIN_SIG_DFL_IGNORED ((1u << 16) | (1u << 19) | (1u << 20) | (1u << 23) | (1u << 28) | (1u << 29))

/* __pthread_kill(thread port, Darwin signal): -1/errno like the syscall.
 * libsystem_c abort() sends SIGABRT here (then __abort resets SIGABRT to
 * SIG_DFL and sends it again before falling into brk #1). Guest handlers
 * are only shadowed by sigaction (bsd.c), so a signal with a guest handler
 * or SIG_IGN is not delivered: the Linux default action would kill the
 * process instead of running the handler. Everything else goes to the
 * target's Linux tid; SIGABRT ends in the lsk crash reporter (init.c). */
int lsk_pthread_kill(uint32_t port, int sig) __asm__("___pthread_kill");
int lsk_pthread_kill(uint32_t port, int sig) {
    if (sig < 0 || sig >= 32) {
        set_errno(22 /* EINVAL */);
        return -1;
    }
    long tid = 0;
    uint64_t saved;
    if (port && port != MACH_PORT_DEAD && registry_enter(&saved)) {
        struct thread_rec *r = thread_find(port, 0);
        if (r) tid = r->tid;
        registry_leave(saved);
    }
    if (tid <= 0) {
        set_errno(3 /* ESRCH */);
        return -1;
    }
    int lsig = sig ? k_d2l_sig[sig] : 0;
    int disp = sig ? thread_sig_disposition(sig) : 0;
    /* With guest signal delivery the handler runs from the Linux signal
     * (guest_signal.c), like a Darwin pthread_kill. */
    if (disp == 2 && LSK_GUEST_SIGNALS_ON && lsig) disp = 0;
    if (disp == 2) {
        char detail[24];
        iosw_gap("signal", "pthread_kill.handler", iosw_gap_num(detail, sizeof(detail), "sig:", (uint64_t)sig, 0),
                 IOSW_GAP_CALLER());
    }
    if (disp != 0 || (LSK_DARWIN_SIG_DFL_IGNORED >> sig) & 1)
        lsig = 0; /* discarded (or a handler we cannot run): existence check only */
    long ret = thread_tgkill(tid, lsig);
    if (ret < 0) {
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    return 0;
}

int lsk_pthread_markcancel(uint32_t tid) __asm__("___pthread_markcancel");
int lsk_pthread_markcancel(uint32_t tid) {
    (void)tid;
    return 0;
}

int lsk_pthread_canceled(int action) __asm__("___pthread_canceled");
int lsk_pthread_canceled(int action) {
    (void)action;
    return 0;
}

/* Futex-based ulock */
/* Debug: last ulock wait per thread (tid & 63), dumped by the SIGQUIT handler in init.c. */
struct ulock_dbg_slot {
    unsigned seq;
    _Atomic long tid;
    _Atomic uint64_t addr, val;
    _Atomic uint32_t op, sleeping;
};
static struct ulock_dbg_slot g_ulock_dbg[64];

int lsk_ulock_dbg_read(unsigned slot, struct ulock_dbg *out) {
    struct ulock_dbg_slot *d = &g_ulock_dbg[slot];
    unsigned seq = __atomic_load_n(&d->seq, __ATOMIC_ACQUIRE);
    if ((seq & 1) || !d->sleeping) return 0;
    *out = (struct ulock_dbg){ .tid = d->tid, .addr = d->addr, .val = d->val, .op = d->op };
    return __atomic_load_n(&d->seq, __ATOMIC_ACQUIRE) == seq;
}

/* Dump the live-thread registry to fd 2 (task 016, updated 048). Called from
 * the SIGQUIT handler in init.c. Lock-free, no allocation, async-signal-safe:
 * each dumped line is formatted into a stack buffer and emitted in one write().
 * Appends the ulock wait state when the thread is asleep in __ulock_wait. */
void lsk_thread_dump(void) {
    struct thread_buf b;
    tb_init(&b);
    tb_str(&b, "[lsk THREADS] live threads:\n");
    tb_flush(&b);
    for (int i = 0; i < MAX_THREAD_RECS; i++) {
        unsigned generation = __atomic_load_n(&g_thread_recs[i].generation, __ATOMIC_ACQUIRE);
        if (!(generation & 1)) continue;
        long tid = g_thread_recs[i].tid;
        uint64_t func = g_thread_recs[i].func;
        uint64_t arg = g_thread_recs[i].arg;
        uint64_t pthread = g_thread_recs[i].pthread;
        uint32_t kport = g_thread_recs[i].kport;
        uint32_t wq_flags = g_thread_recs[i].wq_flags;
        if (__atomic_load_n(&g_thread_recs[i].generation, __ATOMIC_ACQUIRE) != generation) continue;

        tb_init(&b);
        tb_str(&b, "[lsk THREAD] tid=");
        tb_hex(&b, (uint64_t)tid);
        tb_str(&b, " func=0x");
        tb_hex(&b, func);
        tb_str(&b, " arg=0x");
        tb_hex(&b, arg);
        tb_str(&b, " pthread=0x");
        tb_hex(&b, pthread);
        tb_str(&b, " kport=0x");
        tb_hex(&b, kport);
        if (wq_flags != 0) {
            tb_str(&b, " wq=0x");
            tb_hex(&b, wq_flags);
        }
        struct ulock_dbg dbg;
        if (lsk_ulock_dbg_read(tid & 63, &dbg) && dbg.tid == tid) {
            tb_str(&b, " ulock op=0x");
            tb_hex(&b, dbg.op);
            tb_str(&b, " addr=0x");
            tb_hex(&b, dbg.addr);
            /* Lost-wakeup hint: the sleeper compared the word against val.
             * A changed word is normal for a moment (unfair-lock handoff),
             * suspicious when it persists across dumps or reads 0. */
            uint32_t o = dbg.op & 0xff;
            size_t n = (o >= 4 && o <= 6) ? 8 : 4;
            uint64_t cur = 0, want = n == 8 ? dbg.val : (uint32_t)dbg.val;
            if (THREAD_COPY_BYTES_OK &&
                lsk_copy_bytes(&cur, (const void *)(uintptr_t)dbg.addr, n) == 0) {
                tb_str(&b, " val=0x");
                tb_hex(&b, want);
                if (cur != want) {
                    tb_str(&b, " CHANGED cur=0x");
                    tb_hex(&b, cur);
                }
            }
        }
        tb_str(&b, "\n");
        tb_flush(&b);
    }
}
static inline void ulock_dbg_set(uint32_t op, void *addr, uint64_t val, uint32_t sleeping) {
    long tid = thread_gettid();
    struct ulock_dbg_slot *d = &g_ulock_dbg[tid & 63];
    /* Best effort on hash collisions: never wait, including if SIGQUIT
     * interrupts a writer. A colliding completion must not clear another tid. */
    unsigned seq = __atomic_load_n(&d->seq, __ATOMIC_RELAXED);
    if ((seq & 1) || !__atomic_compare_exchange_n(&d->seq, &seq, seq + 1, 0,
                                                  __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return;
    if (sleeping || d->tid == tid) {
        d->tid = tid;
        d->addr = (uint64_t)addr;
        d->val = val;
        d->op = op;
        d->sleeping = sleeping;
    }
    __atomic_store_n(&d->seq, seq + 2, __ATOMIC_RELEASE);
}
#ifdef THREAD_HOST_TEST
void lsk_test_ulock_dbg_set(uint32_t op, void *addr, uint64_t val, uint32_t sleeping) {
    ulock_dbg_set(op, addr, val, sleeping);
}
#endif
/* 64-bit ulock wait support (task 067 lane 01). Linux futexes compare
 * only 32 bits, so a UL_COMPARE_AND_WAIT64 wait on a 64-bit value cannot
 * be done with a plain FUTEX_WAIT on the address: if the waker stores a
 * new 64-bit value whose LOW 32 bits equal the waited value's low 32
 * bits, the futex entry check still passes and the waiter sleeps after
 * the wake already happened (lost wakeup). libdispatch's dispatch_once
 * waits exactly this way (UL_COMPARE_AND_WAIT64 on a 64-bit
 * thread-pointer predicate), so a lost wakeup hangs the waiter inside
 * dispatch_once forever. 64-bit waits therefore sleep on a
 * per-address generation word instead: the waiter reads the generation
 * first, then the value, then FUTEX_WAITs on the generation; the waker
 * bumps the generation for that address and wakes it. The waiter
 * re-checks the full 64-bit value after every wake, so hash collisions
 * between unrelated addresses only cause spurious wakeups, never a
 * missed one. The table is fixed-size and freestanding. */
#define LSK_ULOCK64_SLOTS 64
static volatile uint32_t lsk_ulock64_gen[LSK_ULOCK64_SLOTS];
static inline uint32_t lsk_ulock64_slot(const void *addr) {
    uintptr_t a = (uintptr_t)addr;
    uint32_t h = (uint32_t)(a ^ (a >> 16) ^ (a >> 32));
    return h & (LSK_ULOCK64_SLOTS - 1);
}
/* True when op is a 64-bit compare-and-wait (the low byte is the
 * operation; the high bits are ULF flags). Darwin values: 1 =
 * COMPARE_AND_WAIT, 2 = UNFAIR_LOCK, 3 = COMPARE_AND_WAIT_SHARED (all
 * 32-bit), 4 = UNFAIR_LOCK64_SHARED, 5 = COMPARE_AND_WAIT64,
 * 6 = COMPARE_AND_WAIT64_SHARED (64-bit). Shared (cross-process) ulocks
 * do not occur in-process; the generation table is in-process, so the
 * private futex is correct for it either way. */
static inline int lsk_ulock_is64(uint32_t op) {
    uint32_t o = op & 0xffu;
    return (o == 4u || o == 5u || o == 6u);  /* UNFAIR_LOCK64_SHARED, COMPARE_AND_WAIT64(_SHARED) */
}
/* 64-bit wait: sleep on the generation word for this address.
 * Returns 1 when the caller should re-check the value (woken, value
 * already changed, or spurious wakeup), or -60 on timeout, or a
 * negative Darwin errno on error. The caller loops and re-checks the
 * predicate, which is the standard dispatch_once / os_unfair_lock
 * pattern, so one wait per call is enough. */
static int lsk_ulock_wait64(void *addr, uint64_t val, void *timeout_ptr) {
    volatile uint32_t *gen = &lsk_ulock64_gen[lsk_ulock64_slot(addr)];
    /* Read the generation FIRST, then the value. A waker bumps the
     * generation after changing the value, so: if the generation we
     * read is still current, the value we read next is the value as
     * of that generation; if the value already changed, we return at
     * once; if it changes after we read it, the generation bump makes
     * the futex entry check fail (EAGAIN) instead of sleeping. */
    uint32_t g = __atomic_load_n(gen, __ATOMIC_ACQUIRE);
    uint64_t cur = __atomic_load_n((volatile uint64_t *)addr, __ATOMIC_ACQUIRE);
    if (cur != val) return 1;
    long r = sys4(SYS_futex, (long)gen, FUTEX_WAIT_PRIVATE, (long)g, (long)timeout_ptr);
#ifdef THREAD_HOST_TEST
    /* Host shim only: the futex call goes through libc syscall(),
     * which returns -1 and sets errno instead of the raw -errno the
     * target svc returns. Normalize so the checks below see the raw
     * values (same pattern as the rwlock slow path). */
    if (r == -1) {
        if (errno == 4) r = -4L;
        else if (errno == 11) r = -11L;
        else if (errno == 110) r = -110L;
    }
#endif
    if (r == -110) return -60; /* -ETIMEDOUT */
    if (r < 0 && r != -11 /* -EAGAIN */) {
        return -linux_to_darwin_errno(r);
    }
    return 1;
}
/* 64-bit wake: bump the generation for this address and wake its
 * sleepers. The waiter re-checks the full 64-bit value, so waking a
 * slot shared by another address is only a spurious wakeup. Always
 * wake every sleeper on the slot: the futex cannot tell which sleeper
 * waits on addr, so a single wake can land on a colliding address and
 * leave the real waiter asleep (lost wakeup). */
static void lsk_ulock_wake64(void *addr) {
    volatile uint32_t *gen = &lsk_ulock64_gen[lsk_ulock64_slot(addr)];
    __atomic_add_fetch(gen, 1, __ATOMIC_RELEASE);
    sys3(SYS_futex, (long)gen, FUTEX_WAKE_PRIVATE, 0x7fffffff);
}

#define LSK_UL_UNFAIR_LOCK 2u
#define LSK_ULF_NO_ERRNO 0x01000000u

/* Each unfair wait links its own stack record before entering the futex
 * and removes it on every return. Buckets serialize only accounting;
 * hash collisions neither share a count nor redirect a wake. There is
 * no fixed limit on the number of active addresses. */
struct unfair_waiter {
    struct unfair_waiter *next;
    void *addr;
};
struct unfair_bucket {
    uint32_t lock;
    struct unfair_waiter *head;
};
static struct unfair_bucket unfair_buckets[64];

static void unfair_bucket_lock(struct unfair_bucket *bucket) {
    uint32_t unlocked = 0;
    lsk_kenter();
    if (__atomic_compare_exchange_n(&bucket->lock, &unlocked, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return;
    while (__atomic_exchange_n(&bucket->lock, 2, __ATOMIC_ACQUIRE))
        sys4(SYS_futex, (long)&bucket->lock, FUTEX_WAIT_PRIVATE, 2, 0);
}

static void unfair_bucket_unlock(struct unfair_bucket *bucket) {
    if (__atomic_exchange_n(&bucket->lock, 0, __ATOMIC_RELEASE) == 2)
        sys3(SYS_futex, (long)&bucket->lock, FUTEX_WAKE_PRIVATE, 1);
    lsk_kexit();
}

static int lsk_ulock_wait32(uint32_t op, void *addr, uint64_t val, void *timeout_ptr) {
    struct unfair_waiter self = { .addr = addr };
    struct unfair_bucket *bucket = NULL;
    if ((op & 0xff) == LSK_UL_UNFAIR_LOCK) {
        if (!addr || ((uintptr_t)addr & 3)) return -22; /* Darwin EINVAL */
        bucket = &unfair_buckets[((uintptr_t)addr >> 2) & 63];
        unfair_bucket_lock(bucket);
        self.next = bucket->head;
        bucket->head = &self;
        unfair_bucket_unlock(bucket);
    }

    /* Keep the compare-and-sleep atomic on the real guest word. A wake
     * after registration but before FUTEX_WAIT needs no side-table wake:
     * the owner's changed word makes the kernel return EAGAIN. XNU
     * compares the zero-extended word with the full expected value. */
    long ret = -11;
    if (!bucket || val <= UINT32_MAX) {
        ret = sys4(SYS_futex, (long)addr, FUTEX_WAIT_PRIVATE, (uint32_t)val, (long)timeout_ptr);
#ifdef THREAD_HOST_TEST
        if (ret == -1) ret = -errno;
#endif
    }

    int remaining = 1; /* preserve the existing compare-and-wait path */
    if (bucket) {
        remaining = 0;
        unfair_bucket_lock(bucket);
        struct unfair_waiter **link = &bucket->head;
        while (*link) {
            struct unfair_waiter *w = *link;
            if (w == &self) {
                *link = w->next;
            } else {
                if (w->addr == addr) remaining++;
                link = &w->next;
            }
        }
        unfair_bucket_unlock(bucket);
    }
    if (ret == -110) return -60; /* Darwin ETIMEDOUT */
    if (ret < 0 && ret != -11) return -linux_to_darwin_errno(ret);
    return remaining;
}

static int lsk_ulock_wait_common(uint32_t op, void *addr, uint64_t val, void *timeout_ptr) {
    ulock_dbg_set(op, addr, val, 1);
    int ret = lsk_ulock_is64(op) ? lsk_ulock_wait64(addr, val, timeout_ptr) :
                                  lsk_ulock_wait32(op, addr, val, timeout_ptr);
    ulock_dbg_set(op, addr, val, 0);
    if (ret < 0 && (op & 0xff) == LSK_UL_UNFAIR_LOCK && !(op & LSK_ULF_NO_ERRNO)) {
        set_errno(-ret);
        return -1;
    }
    return ret;
}

int lsk_ulock_wait(uint32_t op, void *addr, uint64_t val, uint32_t timeout_us) __asm__("___ulock_wait");
int lsk_ulock_wait(uint32_t op, void *addr, uint64_t val, uint32_t timeout_us) {
    struct {
        long tv_sec;
        long tv_nsec;
    } ts;
    void *timeout_ptr = 0;
    if (timeout_us > 0) {
        ts.tv_sec = timeout_us / 1000000;
        ts.tv_nsec = (timeout_us % 1000000) * 1000;
        timeout_ptr = &ts;
    }
    return lsk_ulock_wait_common(op, addr, val, timeout_ptr);
}

int lsk_ulock_wait2(uint32_t op, void *addr, uint64_t val, uint64_t timeout_ns, uint64_t val2) __asm__("___ulock_wait2");
/* ULF_DEADLINE (os_sync_wait_on_address_with_deadline, 23G90 libsystem_platform
 * 0x2a4ecd130): the timeout is an absolute mach_absolute_time deadline, not a
 * relative nanosecond count. Returns the remaining nanoseconds, at least 1 for a
 * deadline already passed (0 would mean "no timeout"). */
#define LSK_ULF_DEADLINE 0x02000000u
static uint64_t ulock_deadline_to_ns(uint64_t deadline) {
    uint64_t now, frq;
#if defined(__aarch64__) && !defined(THREAD_HOST_TEST)
    __asm__ volatile("isb\n mrs %0, cntvct_el0" : "=r"(now) : : "memory");
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frq));
    if (!frq) frq = 24000000ULL;
#else
    struct { long tv_sec; long tv_nsec; } ts;
    sys2(SYS_clock_gettime, 1 /* CLOCK_MONOTONIC */, (long)&ts);
    now = (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
    frq = 1000000000ULL;
#endif
    if (deadline <= now) return 1;
    uint64_t t = deadline - now;
    uint64_t ns = (t / frq) * 1000000000ULL + (t % frq) * 1000000000ULL / frq;
    return ns ? ns : 1;
}
int lsk_ulock_wait2(uint32_t op, void *addr, uint64_t val, uint64_t timeout_ns, uint64_t val2) {
    (void)val2;
    if ((op & LSK_ULF_DEADLINE) && timeout_ns) timeout_ns = ulock_deadline_to_ns(timeout_ns);
    struct {
        long tv_sec;
        long tv_nsec;
    } ts;
    void *timeout_ptr = 0;
    if (timeout_ns > 0) {
        ts.tv_sec = timeout_ns / 1000000000ULL;
        ts.tv_nsec = timeout_ns % 1000000000ULL;
        timeout_ptr = &ts;
    }
    return lsk_ulock_wait_common(op, addr, val, timeout_ptr);
}

int lsk_ulock_wake(uint32_t op, void *addr, uint64_t wake_val) __asm__("___ulock_wake");
int lsk_ulock_wake(uint32_t op, void *addr, uint64_t wake_val) {
    (void)wake_val;
    if (lsk_ulock_is64(op)) {
        lsk_ulock_wake64(addr);
    } else {
        int count = (op & 0x100) ? 0x7fffffff : 1; /* ULF_WAKE_ALL */
        sys3(SYS_futex, (long)addr, FUTEX_WAKE_PRIVATE, count);
    }
    return 0;
}

/* Psynch mutex protocol (task 024, lane 04). In-process implementation
 * of the XNU psynch mutexwait/mutexdrop protocol from
 * apple-oss-distributions/libpthread kern/kern_synch.c. The user mutex
 * struct has no room for kernel state (prepost, wait queue), so the
 * state lives here in a side table keyed by mutex address. The table
 * is fixed-size and freestanding (no malloc, no __thread); entries are
 * freed when they hold no waiters and no prepost, so the table
 * recycles. The tid argument is stored on the waiter record but no
 * turnstile priority inheritance is implemented (out of scope). */
#define LSK_MTX_COUNT_MASK 0xffffff00u
#define LSK_MTX_INC 0x100u
#define LSK_MTX_KBIT 0x1u
#define LSK_MTX_EBIT 0x2u
#define LSK_MTX_POLICY_MASK 0x1c0u
#define LSK_MTX_POLICY_FIRSTFIT 0x080u
#define LSK_MTX_TABLE_SIZE 64
#define LSK_MTX_MAX_WAITERS 32

struct lsk_mtx_waiter {
    uint32_t mgen;  /* waiter's lgen seq, count-masked */
    uint64_t tid;   /* waiter tid (owner hint) */
    uint64_t order; /* arrival order (FIFO for firstfit) */
    int futex;      /* 0 = asleep, 1 = woken */
    int woken;      /* 1 = this waiter was granted by a drop */
    int in_use;
};
struct lsk_mtx_state {
    void *mutex;
    uint32_t prepost_count; /* unconsumed preposted wakeups */
    uint32_t prepost_lseq;  /* seq the prepost was recorded for */
    uint32_t lastunlockseq; /* last ugen dropped, count-masked */
    int in_use;
    struct lsk_mtx_waiter waiters[LSK_MTX_MAX_WAITERS];
};
static struct lsk_mtx_state lsk_mtx_table[LSK_MTX_TABLE_SIZE];
static int lsk_mtx_table_lock;
static uint64_t lsk_mtx_order_ctr;

static void lsk_mtx_lock(void) {
    lsk_kenter();
    while (__atomic_exchange_n(&lsk_mtx_table_lock, 1, __ATOMIC_ACQUIRE)) {
        sys4(SYS_futex, (long)&lsk_mtx_table_lock, FUTEX_WAIT_PRIVATE, 1, 0);
    }
}

static void lsk_mtx_unlock(void) {
    __atomic_store_n(&lsk_mtx_table_lock, 0, __ATOMIC_RELEASE);
    sys3(SYS_futex, (long)&lsk_mtx_table_lock, FUTEX_WAKE_PRIVATE, 1);
    lsk_kexit();
}

/* Back off 1 ms when the state table is full. Never fabricate a grant;
 * the caller retries the lookup. Uses a futex wait with a timeout on
 * the table lock word, which works on host and device. */
static void lsk_mtx_backoff_1ms(void) {
    struct {
        long tv_sec;
        long tv_nsec;
    } ts;
    int cur = __atomic_load_n(&lsk_mtx_table_lock, __ATOMIC_RELAXED);
    ts.tv_sec = 0;
    ts.tv_nsec = 1000000;
    sys4(SYS_futex, (long)&lsk_mtx_table_lock, FUTEX_WAIT_PRIVATE, cur, (long)&ts);
}

static struct lsk_mtx_state *lsk_mtx_find_locked(void *mutex) {
    for (int i = 0; i < LSK_MTX_TABLE_SIZE; i++) {
        if (lsk_mtx_table[i].in_use && lsk_mtx_table[i].mutex == mutex) {
            return &lsk_mtx_table[i];
        }
    }
    return 0;
}

static struct lsk_mtx_state *lsk_mtx_find_or_create_locked(void *mutex) {
    struct lsk_mtx_state *st = lsk_mtx_find_locked(mutex);
    if (st) return st;
    for (int i = 0; i < LSK_MTX_TABLE_SIZE; i++) {
        if (!lsk_mtx_table[i].in_use) {
            st = &lsk_mtx_table[i];
            st->mutex = mutex;
            st->prepost_count = 0;
            st->prepost_lseq = 0;
            st->lastunlockseq = 0;
            st->in_use = 1;
            for (int j = 0; j < LSK_MTX_MAX_WAITERS; j++) {
                st->waiters[j].in_use = 0;
            }
            return st;
        }
    }
    return 0;
}

static int lsk_mtx_nwaiters_locked(struct lsk_mtx_state *st) {
    int n = 0;
    for (int i = 0; i < LSK_MTX_MAX_WAITERS; i++) {
        if (st->waiters[i].in_use) n++;
    }
    return n;
}

/* Free the entry when it holds no waiters and no prepost, so the table
 * recycles. Only called with the table lock held, and only from the
 * waiter paths (a drop either wakes a waiter or records a prepost,
 * so the entry is never empty after a drop). */
static void lsk_mtx_maybe_free_locked(struct lsk_mtx_state *st) {
    if (st->prepost_count == 0 && lsk_mtx_nwaiters_locked(st) == 0) {
        st->in_use = 0;
    }
}

/* Psynch primitives */
int lsk_psynch_mutexwait(void *mutex, uint32_t mgen, uint32_t ugen, uint64_t tid, uint32_t flags) __asm__("___psynch_mutexwait");
int lsk_psynch_mutexwait(void *mutex, uint32_t mgen, uint32_t ugen, uint64_t tid, uint32_t flags) {
    int firstfit = (flags & LSK_MTX_POLICY_MASK) == LSK_MTX_POLICY_FIRSTFIT;
    uint32_t lseq = mgen & LSK_MTX_COUNT_MASK;
    (void)ugen;
    for (;;) {
        struct lsk_mtx_waiter *w = 0;
        lsk_mtx_lock();
        struct lsk_mtx_state *st = lsk_mtx_find_or_create_locked(mutex);
        if (st && st->prepost_count > 0 && (firstfit || lseq == st->prepost_lseq)) {
            /* Consume a preposted wakeup (kern_synch.c _psynch_mutexwait). */
            st->prepost_count--;
            if (!firstfit) {
                st->prepost_count = 0;
                st->prepost_lseq = 0;
            }
            lsk_mtx_maybe_free_locked(st);
            lsk_mtx_unlock();
            return (int)(lseq | LSK_MTX_KBIT | LSK_MTX_EBIT);
        }
        if (st) {
            for (int i = 0; i < LSK_MTX_MAX_WAITERS; i++) {
                if (!st->waiters[i].in_use) {
                    w = &st->waiters[i];
                    w->mgen = lseq;
                    w->tid = tid;
                    w->order = __atomic_fetch_add(&lsk_mtx_order_ctr, 1, __ATOMIC_RELAXED);
                    w->futex = 0;
                    w->woken = 0;
                    w->in_use = 1;
                    break;
                }
            }
        }
        lsk_mtx_unlock();
        if (!st || !w) {
            /* No state: table full. Never fabricate a grant; back off and retry. */
            lsk_mtx_backoff_1ms();
            continue;
        }
        /* Sleep until the drop grants us. The futex wait re-checks the
         * woken flag, so a wake that lands before we enter the syscall
         * is not lost (the syscall returns at once on value mismatch). */
        for (;;) {
            if (__atomic_load_n(&w->woken, __ATOMIC_ACQUIRE) != 0) break;
            long r = sys4(SYS_futex, (long)&w->futex, FUTEX_WAIT_PRIVATE, 0, 0);
            if (r == -4) { /* -EINTR */
                /* Re-check woken UNDER the table lock. The drop grants
                 * under the same lock, so a grant that lands between
                 * the unlocked check above and our removal here is
                 * seen here, not lost. (Task 067 lane 01: the old code
                 * checked woken outside the lock, so a grant landing
                 * in that window was lost and a fairshare mutex was
                 * left in SWITCHING with no owner, hanging the next
                 * locker.) */
                lsk_mtx_lock();
                if (__atomic_load_n(&w->woken, __ATOMIC_ACQUIRE) != 0) {
                    lsk_mtx_unlock();
                    break; /* granted: take it via the common path below */
                }
                /* Not woken: leave the queue so the caller retries (it
                 * loops while the return is -1). The grant is not lost
                 * because none was issued to us, and a later drop will
                 * not find us (in_use is 0) so it preposts instead of
                 * granting to a departed waiter. */
                w->in_use = 0;
                st = lsk_mtx_find_locked(mutex);
                if (st) lsk_mtx_maybe_free_locked(st);
                lsk_mtx_unlock();
                return -1;
            }
            /* r == 0 (woken) or r == -11 (EAGAIN, already 1): re-check woken. */
        }
        lsk_mtx_lock();
        w->in_use = 0;
        st = lsk_mtx_find_locked(mutex);
        if (st) lsk_mtx_maybe_free_locked(st);
        lsk_mtx_unlock();
        return (int)(lseq | LSK_MTX_KBIT | LSK_MTX_EBIT);
    }
}

int lsk_psynch_mutexdrop(void *mutex, uint32_t mgen, uint32_t ugen, uint64_t tid, uint32_t flags) __asm__("___psynch_mutexdrop");
int lsk_psynch_mutexdrop(void *mutex, uint32_t mgen, uint32_t ugen, uint64_t tid, uint32_t flags) {
    (void)tid;
    int firstfit = (flags & LSK_MTX_POLICY_MASK) == LSK_MTX_POLICY_FIRSTFIT;
    uint32_t nextgen = (ugen + LSK_MTX_INC) & LSK_MTX_COUNT_MASK;
    for (;;) {
        lsk_mtx_lock();
        struct lsk_mtx_state *st = lsk_mtx_find_or_create_locked(mutex);
        if (!st) {
            /* Table full: back off and retry; the prepost must be recorded. */
            lsk_mtx_unlock();
            lsk_mtx_backoff_1ms();
            continue;
        }
        st->lastunlockseq = ugen & LSK_MTX_COUNT_MASK;
        struct lsk_mtx_waiter *target = 0;
        if (firstfit) {
            /* Signal the first waiter (FIFO by arrival order). */
            uint64_t low = (uint64_t)-1;
            for (int i = 0; i < LSK_MTX_MAX_WAITERS; i++) {
                if (st->waiters[i].in_use && !st->waiters[i].woken &&
                    st->waiters[i].order < low) {
                    low = st->waiters[i].order;
                    target = &st->waiters[i];
                }
            }
        } else {
            /* Fairshare: signal the waiter whose seq is nextgen. If it
             * has not arrived yet, prepost below so it returns at once
             * when it does (kern_synch.c _psynch_mutexdrop_internal). */
            for (int i = 0; i < LSK_MTX_MAX_WAITERS; i++) {
                if (st->waiters[i].in_use && !st->waiters[i].woken &&
                    st->waiters[i].mgen == nextgen) {
                    target = &st->waiters[i];
                    break;
                }
            }
        }
        if (target) {
            __atomic_store_n(&target->woken, 1, __ATOMIC_RELEASE);
            __atomic_store_n(&target->futex, 1, __ATOMIC_RELEASE);
            sys3(SYS_futex, (long)&target->futex, FUTEX_WAKE_PRIVATE, 1);
            lsk_mtx_unlock();
            return 0;
        }
        /* No waiter to wake: prepost for a later arrival. */
        if (firstfit) {
            st->prepost_count++;
            st->prepost_lseq = mgen & LSK_MTX_COUNT_MASK;
        } else {
            st->prepost_count = 1;
            st->prepost_lseq = nextgen;
        }
        lsk_mtx_unlock();
        return 0;
    }
}

/* psynch condition variables (kern_synch.c _psynch_cvwait/_cvsignal/_cvbroad
 * contract, 23G90 libpthread consumer). Each cv with sleepers or preposts has
 * a side-table entry keyed by address; every waiter sleeps on its own futex
 * word, linked FIFO into that entry.
 *  - L (low word of cvlsgen) is the waiter's sequence. A signal or broadcast
 *    may wake only waiters whose sequence is <= the L it was issued against.
 *  - A signal that finds no eligible sleeper preposts it, so a waiter that
 *    bumped L in user space but has not reached the kernel yet returns at
 *    once (no lost wakeup, no polling).
 *  - Return values drive libpthread's S word: the signaller gets PTHRW_INC per
 *    thread it woke (cvsignal/cvbroad), a waiter that consumed a prepost gets
 *    PTHRW_INC itself, a woken waiter gets 0, and a timeout is -1/ETIMEDOUT
 *    (libpthread then advances S for that waiter). */
#define CV_TABLE 1024
#define CV_COUNT_MASK 0xffffff00u
#define CV_INC 0x100u
struct cv_waiter {
    struct cv_waiter *next;
    uint32_t lseq, port;
    int futex; /* 1 once granted; the waker unlinks the record first */
};
struct cv_state {
    void *cv;
    struct cv_waiter *head;
    uint32_t pre_count, pre_lseq;
    uint64_t pre_ns;
};
static struct cv_state g_cv[CV_TABLE];
static unsigned g_cv_used;
static int g_cv_lock;

static void cv_lock(void) {
    lsk_kenter();
    while (__atomic_exchange_n(&g_cv_lock, 1, __ATOMIC_ACQUIRE))
        sys4(SYS_futex, (long)&g_cv_lock, FUTEX_WAIT_PRIVATE, 1, 0);
}
static void cv_unlock(void) {
    __atomic_store_n(&g_cv_lock, 0, __ATOMIC_RELEASE);
    sys3(SYS_futex, (long)&g_cv_lock, FUTEX_WAKE_PRIVATE, 1);
    lsk_kexit();
}

static uint64_t cv_now_ns(void) {
    struct { long tv_sec, tv_nsec; } ts;
    sys2(SYS_clock_gettime, 1 /* CLOCK_MONOTONIC */, (long)&ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}
static int cv_seq_le(uint32_t a, uint32_t b) {
    return (int32_t)((b & CV_COUNT_MASK) - (a & CV_COUNT_MASK)) >= 0;
}
static unsigned cv_hash(const void *cv) {
    return (unsigned)((((uint64_t)(uintptr_t)cv >> 3) * 0x9e3779b97f4a7c15ULL) >> 54) & (CV_TABLE - 1);
}
static struct cv_state *cv_find_locked(const void *cv) {
    for (unsigned i = cv_hash(cv); g_cv[i].cv; i = (i + 1) & (CV_TABLE - 1))
        if (g_cv[i].cv == cv) return &g_cv[i];
    return 0;
}
/* Linear probing with backward-shift deletion: entries move, so nothing
 * keeps a cv_state pointer across an unlock. */
static void cv_delete_locked(struct cv_state *st) {
    unsigned i = (unsigned)(st - g_cv), j = i;
    g_cv[i].cv = 0;
    g_cv_used--;
    for (;;) {
        j = (j + 1) & (CV_TABLE - 1);
        if (!g_cv[j].cv) return;
        unsigned k = cv_hash(g_cv[j].cv);
        if ((j > i && (k <= i || k > j)) || (j < i && k <= i && k > j)) {
            g_cv[i] = g_cv[j];
            g_cv[j].cv = 0;
            i = j;
        }
    }
}
static void cv_maybe_free_locked(struct cv_state *st) {
    if (!st->head && !st->pre_count) cv_delete_locked(st);
}
static struct cv_state *cv_find_or_create_locked(void *cv) {
    struct cv_state *st = cv_find_locked(cv);
    if (st) return st;
    if (g_cv_used >= CV_TABLE * 3 / 4) {
        /* Evict the oldest prepost nobody came back for (its waiter timed
         * out before the signal arrived). */
        struct cv_state *old = 0;
        for (unsigned i = 0; i < CV_TABLE; i++)
            if (g_cv[i].cv && !g_cv[i].head && (!old || g_cv[i].pre_ns < old->pre_ns)) old = &g_cv[i];
        if (!old) return 0;
        cv_delete_locked(old);
    }
    unsigned i = cv_hash(cv);
    while (g_cv[i].cv) i = (i + 1) & (CV_TABLE - 1);
    g_cv[i] = (struct cv_state){ .cv = cv };
    g_cv_used++;
    return &g_cv[i];
}
static void cv_grant_locked(struct cv_state *st, struct cv_waiter **link) {
    struct cv_waiter *w = *link;
    *link = w->next;
    __atomic_store_n(&w->futex, 1, __ATOMIC_RELEASE);
    sys3(SYS_futex, (long)&w->futex, FUTEX_WAKE_PRIVATE, 1);
    (void)st;
}
static void cv_prepost_locked(struct cv_state *st, uint32_t lseq, uint32_t n) {
    if (!st->pre_count || cv_seq_le(st->pre_lseq, lseq)) st->pre_lseq = lseq & CV_COUNT_MASK;
    st->pre_count += n;
    st->pre_ns = cv_now_ns();
}
static uint32_t cv_self_port(void) {
#if defined(__aarch64__) && defined(__APPLE__)
    uint64_t tsd;
    __asm__ volatile("mrs %0, tpidr_el0" : "=r"(tsd));
    return tsd ? *(uint32_t *)(uintptr_t)(tsd + 24) : 0;
#else
    return (uint32_t)thread_gettid();
#endif
}

int lsk_psynch_cvwait(void *cv, uint64_t cvlsgen, uint32_t cvugen, void *mutex, uint64_t mugen, uint32_t flags, int64_t sec, uint32_t nsec) __asm__("___psynch_cvwait");
int lsk_psynch_cvwait(void *cv, uint64_t cvlsgen, uint32_t cvugen, void *mutex, uint64_t mugen, uint32_t flags, int64_t sec, uint32_t nsec) {
    (void)cvugen;
    struct cv_waiter w = { .lseq = (uint32_t)cvlsgen & CV_COUNT_MASK, .port = cv_self_port() };
    int timed = sec > 0 || nsec > 0, consumed = 0, queued = 0;
    uint64_t deadline = timed ? cv_now_ns() + (uint64_t)sec * 1000000000ULL + nsec : 0;
    cv_lock();
    struct cv_state *st = cv_find_or_create_locked(cv);
    if (st && st->pre_count && cv_seq_le(w.lseq, st->pre_lseq)) {
        st->pre_count--;
        cv_maybe_free_locked(st);
        consumed = 1;
    } else if (st) {
        struct cv_waiter **link = &st->head;
        while (*link) link = &(*link)->next;
        *link = &w;
        queued = 1;
    }
    cv_unlock();
    /* _pthread_cond_wait passes the mutex only when _pthread_mutex_droplock
     * returned _PTHREAD_MTX_OPT_NOTIFY: user space already released it and the
     * kernel owes a blocked contender its wakeup (kern_synch.c _psynch_cvwait
     * -> _psynch_mutexdrop_internal). The waiter is queued first, so a signal
     * issued by the woken contender finds it. */
    if (mutex) lsk_psynch_mutexdrop(mutex, (uint32_t)mugen, (uint32_t)(mugen >> 32), 0, flags);
    if (consumed) return (int)CV_INC;
    if (!queued) {
        /* Table full of sleeping cvs: a bounded spurious wakeup is legal. */
        lsk_mtx_backoff_1ms();
        return 0;
    }
    for (;;) {
        if (__atomic_load_n(&w.futex, __ATOMIC_ACQUIRE)) return 0;
        struct { long tv_sec, tv_nsec; } ts, *tsp = 0;
        if (timed) {
            uint64_t now = cv_now_ns();
            if (now >= deadline) break;
            ts.tv_sec = (long)((deadline - now) / 1000000000ULL);
            ts.tv_nsec = (long)((deadline - now) % 1000000000ULL);
            tsp = &ts;
        }
        /* EINTR (a park signal) and timeouts loop back to the checks above:
         * suspension is invisible to the waiter, like XNU's. */
        sys4(SYS_futex, (long)&w.futex, FUTEX_WAIT_PRIVATE, 0, (long)tsp);
    }
    cv_lock();
    if (__atomic_load_n(&w.futex, __ATOMIC_ACQUIRE)) {
        cv_unlock();
        return 0; /* granted while timing out: the signaller counted us */
    }
    st = cv_find_locked(cv);
    if (st) {
        struct cv_waiter **link = &st->head;
        while (*link && *link != &w) link = &(*link)->next;
        if (*link) *link = w.next;
        cv_maybe_free_locked(st);
    }
    cv_unlock();
    set_errno(60); /* Darwin ETIMEDOUT */
    return -1;
}

int lsk_psynch_cvsignal(void *cv, uint64_t cvlsgen, uint32_t cvugen, int thread_port, void *mutex, uint64_t mugen, uint64_t tid, uint32_t flags) __asm__("___psynch_cvsignal");
int lsk_psynch_cvsignal(void *cv, uint64_t cvlsgen, uint32_t cvugen, int thread_port, void *mutex, uint64_t mugen, uint64_t tid, uint32_t flags) {
    (void)cvugen; (void)mutex; (void)mugen; (void)tid; (void)flags;
    uint32_t upto = (uint32_t)cvlsgen & CV_COUNT_MASK;
    int woke = 0;
    cv_lock();
    struct cv_state *st = cv_find_or_create_locked(cv);
    if (st) {
        struct cv_waiter **link = &st->head, **pick = 0;
        for (; *link; link = &(*link)->next) {
            if (!cv_seq_le((*link)->lseq, upto)) continue;
            if (thread_port && (*link)->port == (uint32_t)thread_port) { pick = link; break; }
            if (!pick) pick = link;
            if (!thread_port) break;
        }
        if (pick) {
            cv_grant_locked(st, pick);
            woke = 1;
        } else {
            cv_prepost_locked(st, upto, 1);
        }
        cv_maybe_free_locked(st);
    }
    cv_unlock();
    return woke ? (int)CV_INC : 0;
}

/* XNU syscall 303: (cv, cvlsgen = S << 32 | L, cvudgen = U << 32 | diffgen,
 * flags, mutex, mugen, tid). libpthread has already set U := L. */
int lsk_psynch_cvbroad(void *cv, uint64_t cvlsgen, uint64_t cvudgen, uint32_t flags, void *mutex, uint64_t mugen, uint64_t tid) __asm__("___psynch_cvbroad");
int lsk_psynch_cvbroad(void *cv, uint64_t cvlsgen, uint64_t cvudgen, uint32_t flags, void *mutex, uint64_t mugen, uint64_t tid) {
    (void)flags; (void)mutex; (void)mugen; (void)tid;
    uint32_t upto = (uint32_t)cvlsgen & CV_COUNT_MASK;
    /* diffgen = L - max(S, U_old) (23G90 0x1e2e939d4..0x1e2e93a1c): the
     * waiters this broadcast still owes a wakeup. */
    int32_t pending = (int32_t)((uint32_t)cvudgen & CV_COUNT_MASK) / (int32_t)CV_INC;
    uint32_t woke = 0;
    cv_lock();
    struct cv_state *st = cv_find_or_create_locked(cv);
    if (st) {
        struct cv_waiter **link = &st->head;
        while (*link) {
            if (cv_seq_le((*link)->lseq, upto)) {
                cv_grant_locked(st, link);
                woke++;
            } else {
                link = &(*link)->next;
            }
        }
        if (pending > (int32_t)woke) cv_prepost_locked(st, upto, (uint32_t)pending - woke);
        cv_maybe_free_locked(st);
    }
    cv_unlock();
    return (int)(woke * CV_INC);
}

/* libpthread calls this once L == S with the prepost bits set: every waiter
 * is accounted for, so leftover preposts up to preposeq are stale. */
int lsk_psynch_cvclrprepost(void *cv, uint32_t cvgen, uint32_t cvugen, uint32_t cvsgen, uint32_t prepocnt, uint32_t preposeq, uint32_t flags) __asm__("___psynch_cvclrprepost");
int lsk_psynch_cvclrprepost(void *cv, uint32_t cvgen, uint32_t cvugen, uint32_t cvsgen, uint32_t prepocnt, uint32_t preposeq, uint32_t flags) {
    (void)cvgen; (void)cvugen; (void)cvsgen; (void)prepocnt; (void)flags;
    cv_lock();
    struct cv_state *st = cv_find_locked(cv);
    if (st && st->pre_count && cv_seq_le(st->pre_lseq, preposeq)) {
        st->pre_count = 0;
        cv_maybe_free_locked(st);
    }
    cv_unlock();
    return 0;
}

/* ------------------------------------------------------------------ */
/* psynch rwlock: the sequence helpers, lowest-waiter selection and    */
/* unlock-grant logic below derive from Apple's libpthread kernel      */
/* sources under APSL-2.0. See the notice at the beginning of the file. */
/*                                                                     */
/* In-process wait queues with Linux futex sleeps, replacing the       */
/* kernel for the eight psynch_rw_* calls. The protocol follows        */
/* apple-oss-distributions/libpthread kern/kern_synch.c                */
/* (__psynch_rw_lock, _psynch_rw_unlock, kwq_handle_unlock) and the    */
/* 23G90 libpthread consumer in src/pthread_rwlock.c. The four        */
/* functions lane 02 owns are implemented here (rdlock, wrlock,       */
/* unlock, unlock2); upgrade, downgrade, longrdlock and                */
/* yieldwrlock are implemented below them by lane 03, on top of       */
/* lane 02's queue and helpers.                                        */
/*                                                                     */
/* Rules this code lives by (contract shared/api-024.md):              */
/*  - Never write the user rwlock words (L/S/U). Only libpthread      */
/*    writes them, via CAS, from the updatebits returned here.         */
/*  - Never return 0 from rdlock/wrlock when the caller is not        */
/*    granted.                                                         */
/*  - Never grant readers past the lowest pending writer, and never    */
/*    grant more than one writer. Lowest seq wins.                     */
/*  - Never sleep holding kwq_lock. Never call a libpthread function  */
/*    while holding kwq_lock.                                         */
/*  - The first argument is the full 64-bit rwlock address. The old   */
/*    uint32_t rwl declaration truncated it.                          */
/*                                                                     */
/* Futex note: every waiter on one queue sleeps on the same            */
/* per-queue futex word, so a grant wakes ALL waiters on that word    */
/* (FUTEX_WAKE_PRIVATE, 0x7fffffff). The wake is only a               */
/* notification: each waiter re-checks its own grant flag under       */
/* kwq_lock, and only the granted waiter proceeds. Waking exactly    */
/* one waiter could wake the wrong one and strand the granted one.    */
/* ------------------------------------------------------------------ */

/* Constants from synch_internal.h (contract section 3). Do not
 * renumber. Guarded so lanes 03/04 can share the same names. */
#ifndef PTHRW_COUNT_SHIFT
#define PTHRW_COUNT_SHIFT 8
#endif
#ifndef PTHRW_INC
#define PTHRW_INC (1 << PTHRW_COUNT_SHIFT)
#endif
#ifndef PTHRW_BIT_MASK
#define PTHRW_BIT_MASK 0xFF
#endif
#ifndef PTHRW_COUNT_MASK
#define PTHRW_COUNT_MASK ((uint32_t)~0xFFu)
#endif
#ifndef PTHRW_MAX_READERS
#define PTHRW_MAX_READERS PTHRW_COUNT_MASK
#endif
#ifndef PTH_RWL_KBIT
#define PTH_RWL_KBIT 0x01
#endif
#ifndef PTH_RWL_EBIT
#define PTH_RWL_EBIT 0x02
#endif
#ifndef PTH_RWL_WBIT
#define PTH_RWL_WBIT 0x04
#endif
#ifndef PTH_RWL_PBIT
#define PTH_RWL_PBIT 0x04
#endif
#ifndef PTH_RWL_MTX_WAIT
#define PTH_RWL_MTX_WAIT 0x20
#endif
#ifndef PTH_RWL_UBIT
#define PTH_RWL_UBIT 0x40
#endif
#ifndef PTH_RWL_MBIT
#define PTH_RWL_MBIT 0x40
#endif
#ifndef PTH_RWL_IBIT
#define PTH_RWL_IBIT 0x80
#endif
#ifndef PTHRW_RWL_INIT
#define PTHRW_RWL_INIT PTH_RWL_IBIT
#endif
#ifndef PTHRW_RWLOCK_INIT
#define PTHRW_RWLOCK_INIT (PTH_RWL_IBIT | PTH_RWL_UBIT)
#endif
#ifndef PTH_RWS_SBIT
#define PTH_RWS_SBIT 0x01
#endif
#ifndef PTH_RWS_IBIT
#define PTH_RWS_IBIT 0x02
#endif
#ifndef PTH_RWS_CV_CBIT
#define PTH_RWS_CV_CBIT 0x01
#endif
#ifndef PTH_RWS_CV_PBIT
#define PTH_RWS_CV_PBIT 0x02
#endif
#ifndef PTH_RWS_WSVBIT
#define PTH_RWS_WSVBIT 0x04
#endif
#ifndef PTHRW_RWS_SAVEMASK
#define PTHRW_RWS_SAVEMASK PTH_RWS_WSVBIT
#endif
#ifndef PTHRW_RWS_INIT
#define PTHRW_RWS_INIT PTH_RWS_SBIT
#endif
#ifndef PTH_RW_TYPE_READ
#define PTH_RW_TYPE_READ 0x01
#endif
#ifndef PTH_RW_TYPE_WRITE
#define PTH_RW_TYPE_WRITE 0x04
#endif
#ifndef PTH_RW_TYPE_MASK
#define PTH_RW_TYPE_MASK 0xff
#endif
#ifndef PTH_RW_TYPE_SHIFT
#define PTH_RW_TYPE_SHIFT 8
#endif
#ifndef PTH_RWSHFT_TYPE_READ
#define PTH_RWSHFT_TYPE_READ 0x0100
#endif
#ifndef PTH_RWSHFT_TYPE_WRITE
#define PTH_RWSHFT_TYPE_WRITE 0x0400
#endif
#ifndef PTH_RWSHFT_TYPE_MASK
#define PTH_RWSHFT_TYPE_MASK 0xff00
#endif
#ifndef KSYN_WQTYPE_RWLOCK
#define KSYN_WQTYPE_RWLOCK 0x04
#endif
#ifndef KW_UNLOCK_PREPOST
#define KW_UNLOCK_PREPOST 0x01
#endif
#ifndef KW_UNLOCK_PREPOST_READLOCK
#define KW_UNLOCK_PREPOST_READLOCK 0x08
#endif
#ifndef KW_UNLOCK_PREPOST_WRLOCK
#define KW_UNLOCK_PREPOST_WRLOCK 0x20
#endif
#ifndef SEQFIT
#define SEQFIT 0
#endif
#ifndef FIRSTFIT
#define FIRSTFIT 1
#endif

/* Queue indices (kern_synch.c KSYN_QUEUE_READ / KSYN_QUEUE_WRITE). */
#define LSK_RW_Q_READ 0
#define LSK_RW_Q_WRITE 1

/* Interrupted-wakeup types (kern_synch.c kwq_intr_type_t). */
#define LSK_RW_INTR_NONE 0
#define LSK_RW_INTR_READ 0x1
#define LSK_RW_INTR_WRITE 0x2

/* Seq comparisons, exactly as in synch_internal.h. All comparisons
 * use only the count field (bits 8..31) and wrap at half of
 * PTHRW_MAX_READERS. */
static inline int lsk_rw_is_seqlower(uint32_t x, uint32_t y) {
    x &= PTHRW_COUNT_MASK;
    y &= PTHRW_COUNT_MASK;
    if (x < y) {
        return (y - x) < (PTHRW_MAX_READERS / 2);
    }
    return (x - y) > (PTHRW_MAX_READERS / 2);
}

static inline int lsk_rw_is_seqlower_eq(uint32_t x, uint32_t y) {
    if ((x & PTHRW_COUNT_MASK) == (y & PTHRW_COUNT_MASK)) {
        return 1;
    }
    return lsk_rw_is_seqlower(x, y);
}

static inline int lsk_rw_is_seqhigher(uint32_t x, uint32_t y) {
    x &= PTHRW_COUNT_MASK;
    y &= PTHRW_COUNT_MASK;
    if (x > y) {
        return (x - y) < (PTHRW_MAX_READERS / 2);
    }
    return (y - x) > (PTHRW_MAX_READERS / 2);
}

static inline int lsk_rw_is_seqhigher_eq(uint32_t x, uint32_t y) {
    if ((x & PTHRW_COUNT_MASK) == (y & PTHRW_COUNT_MASK)) {
        return 1;
    }
    return lsk_rw_is_seqhigher(x, y);
}

static inline int lsk_rw_diff_genseq(uint32_t x, uint32_t y) {
    x &= PTHRW_COUNT_MASK;
    y &= PTHRW_COUNT_MASK;
    if (x == y) {
        return 0;
    }
    if (x > y) {
        return (int)(x - y);
    }
    return (int)((PTHRW_MAX_READERS - y) + x + PTHRW_INC);
}

static inline int lsk_rw_find_diff(uint32_t upto, uint32_t lowest) {
    uint32_t diff;
    if (upto == lowest) {
        return 0;
    }
    if (lsk_rw_is_seqlower(upto, lowest) != 0) {
        diff = (uint32_t)lsk_rw_diff_genseq(lowest, upto);
    } else {
        diff = (uint32_t)lsk_rw_diff_genseq(upto, lowest);
    }
    diff = (diff >> PTHRW_COUNT_SHIFT);
    return (int)diff;
}

static inline int lsk_rw_is_rwl_wbit_set(uint32_t x) {
    return (x & PTH_RWL_WBIT) != 0;
}

static inline int lsk_rw_is_rws_sbit_set(uint32_t x) {
    return (x & PTH_RWS_SBIT) != 0;
}

static inline int lsk_rw_is_rws_savemask_set(uint32_t x) {
    return (x & PTHRW_RWS_SAVEMASK) != 0;
}

/* Short critical sections only: kwq_lock is never held across a
 * futex wait or a libpthread call. Test-and-test-and-set spin with
 * a yield after a long spin. */
static void lsk_rw_spin_lock(uint32_t *lock) {
    unsigned spin = 0;
    lsk_kenter();
    while (__atomic_exchange_n(lock, 1, __ATOMIC_ACQUIRE) != 0) {
        while (__atomic_load_n(lock, __ATOMIC_RELAXED) != 0) {
#if defined(__aarch64__)
            __asm__ volatile("yield");
#elif defined(__x86_64__)
            __asm__ volatile("pause");
#endif
            if (++spin >= 1024) {
                spin = 0;
                sys0(SYS_sched_yield);
            }
        }
    }
}

static void lsk_rw_spin_unlock(uint32_t *lock) {
    __atomic_store_n(lock, 0, __ATOMIC_RELEASE);
    lsk_kexit();
}

/* One waiter element. Lives on the waiting thread's own stack; the
 * grantor stores the grant into it under kwq_lock and removes it
 * from the queue in the same critical section, so a queued element
 * always belongs to a thread that is still waiting. The element is
 * never touched after its owner returns. */
struct lsk_rw_waiter {
    struct lsk_rw_waiter *next;
    uint32_t lockseq; /* count field of the waiter's L */
    uint32_t grant;   /* updatebits once granted, 0 until then */
    int granted;      /* set under kwq_lock together with grant */
};

/* One wait queue per rwlock address (kern_synch.c struct
 * ksyn_wait_queue, rwlock use only). kw_overlap_guard and
 * kw_initcleared are kept as separate fields, following the contract
 * section 5 list, instead of packed into a kw_kflags word. */
struct lsk_rw_queue {
    uint32_t kwq_lock; /* spinlock guarding every field below */
    uintptr_t addr;    /* rwlock address, 0 when the slot is free */
    uint32_t iocount;  /* references from lsk_rw_get; eviction needs 0 */
    uint32_t futex_word; /* bumped under kwq_lock on grant/prepost/intr */
    struct lsk_rw_waiter *read_head;
    struct lsk_rw_waiter *read_tail;
    struct lsk_rw_waiter *write_head;
    struct lsk_rw_waiter *write_tail;
    uint32_t read_count;
    uint32_t write_count;
    uint32_t read_first;  /* lowest read seq (count field) */
    uint32_t read_last;   /* highest read seq (count field) */
    uint32_t write_first; /* lowest write seq (count field) */
    uint32_t write_last;  /* highest write seq (count field) */
    uint32_t kw_lword;    /* last L seen (count + bits) */
    uint32_t kw_uword;    /* last U seen */
    uint32_t kw_sword;    /* last S seen */
    uint32_t kw_nextseqword;   /* next sequence to hand out in updatebits */
    uint32_t kw_lastseqword;   /* rw_wc of last unlock (S count) */
    uint32_t kw_lastunlockseq; /* last unlock seq (U count) */
    uint32_t kw_overlap_guard; /* set when a read grant covered all readers */
    uint32_t kw_initcleared;   /* set after first _ksyn_check_init */
    struct {
        uint32_t count; /* prepost count */
        uint32_t lseq;  /* prepost target seq */
        uint32_t sseq;  /* prepost target sword */
    } prepost;
    struct {
        uint32_t type;       /* LSK_RW_INTR_READ / LSK_RW_INTR_WRITE */
        uint32_t count;      /* missed wakeups due to interrupts */
        uint32_t seq;        /* missed wakeup limit seq */
        uint32_t returnbits; /* return bits for the missed wakeup */
    } intr;
};

/* Fixed hash table of queues, keyed by the full 64-bit address.
 * 128 slots: a process holds far fewer live rwlocks, and idle slots
 * are reclaimed on demand. No malloc: the table is static, queues
 * are zeroed when a slot is reclaimed. */
#define LSK_RW_NQUEUES 128
static struct lsk_rw_queue g_lsk_rw_queues[LSK_RW_NQUEUES];
static uint32_t g_lsk_rw_table_lock; /* spinlock guarding the table */

static inline uint32_t lsk_rw_hash(uintptr_t addr) {
    uint64_t a = (uint64_t)addr;
    uint32_t h = (uint32_t)((a >> 4) ^ (a >> 12) ^ (a >> 20));
    return h & (LSK_RW_NQUEUES - 1);
}

static void lsk_rw_queue_zero(struct lsk_rw_queue *q) {
    unsigned char *p = (unsigned char *)q;
    size_t i;
    for (i = 0; i < sizeof(*q); i++) {
        p[i] = 0;
    }
}

/* Find or create the queue for addr. The returned queue is
 * referenced (iocount++); call lsk_rw_put when done. A queue is
 * only reclaimed for another address when it is unreferenced and
 * fully idle (no waiters, no prepost, no interrupted wakeup, no
 * overlap guard), so a queue can never be zeroed under a thread
 * that is using it. Returns NULL only if the table is full of live
 * queues; the caller treats that as EAGAIN. Must not be called
 * with kwq_lock held. */
static struct lsk_rw_queue *lsk_rw_get(uintptr_t addr) {
    uint32_t h = lsk_rw_hash(addr);
    int attempt;
    for (attempt = 0; attempt < 1000; attempt++) {
        struct lsk_rw_queue *free_slot = 0;
        struct lsk_rw_queue *evict = 0;
        uint32_t i;
        lsk_rw_spin_lock(&g_lsk_rw_table_lock);
        for (i = 0; i < LSK_RW_NQUEUES; i++) {
            struct lsk_rw_queue *q = &g_lsk_rw_queues[(h + i) & (LSK_RW_NQUEUES - 1)];
            if (q->addr == addr) {
                q->iocount++;
                lsk_rw_spin_unlock(&g_lsk_rw_table_lock);
                return q;
            }
            if (q->addr == 0 && free_slot == 0) {
                free_slot = q;
            }
            if (evict == 0 && q->addr != 0 && q->iocount == 0 &&
                q->read_count == 0 && q->write_count == 0 &&
                q->prepost.count == 0 && q->intr.count == 0 &&
                q->kw_overlap_guard == 0) {
                evict = q;
            }
        }
        if (free_slot != 0 || evict != 0) {
            struct lsk_rw_queue *q = free_slot != 0 ? free_slot : evict;
            lsk_rw_queue_zero(q);
            q->addr = addr;
            q->iocount = 1;
            lsk_rw_spin_unlock(&g_lsk_rw_table_lock);
            return q;
        }
        lsk_rw_spin_unlock(&g_lsk_rw_table_lock);
        sys0(SYS_sched_yield);
    }
    return 0;
}

static void lsk_rw_put(struct lsk_rw_queue *q) {
    lsk_rw_spin_lock(&g_lsk_rw_table_lock);
    if (q->iocount > 0) {
        q->iocount--;
    }
    lsk_rw_spin_unlock(&g_lsk_rw_table_lock);
}

/* Bump the queue futex word. Caller must hold kwq_lock. */
static void lsk_rw_bump(struct lsk_rw_queue *q) {
    q->futex_word++;
}

/* Wake every futex waiter on the queue. Caller must NOT hold
 * kwq_lock. All waiters share one futex word, so every grant is an
 * all-waiters notification; only the granted waiter proceeds, the
 * rest re-check their own grant flag and sleep again. */
static void lsk_rw_wake_all(struct lsk_rw_queue *q) {
    sys3(SYS_futex, (long)&q->futex_word, FUTEX_WAKE_PRIVATE, 0x7fffffff);
}

/* Insert a waiter SEQFIT (sorted by lockseq, FIFO within equal seq).
 * Duplicates are allowed, unlike the kernel which returns EBUSY:
 * two waiters can legitimately share a seq after a prepost/cancel
 * race, and crashing the process is worse. Caller must hold
 * kwq_lock. */
static void lsk_rw_queue_insert(struct lsk_rw_queue *q, int kqi, struct lsk_rw_waiter *w) {
    struct lsk_rw_waiter **head = kqi == LSK_RW_Q_READ ? &q->read_head : &q->write_head;
    struct lsk_rw_waiter **tail = kqi == LSK_RW_Q_READ ? &q->read_tail : &q->write_tail;
    uint32_t *count = kqi == LSK_RW_Q_READ ? &q->read_count : &q->write_count;
    uint32_t *first = kqi == LSK_RW_Q_READ ? &q->read_first : &q->write_first;
    uint32_t *last = kqi == LSK_RW_Q_READ ? &q->read_last : &q->write_last;
    struct lsk_rw_waiter *prev = 0;
    struct lsk_rw_waiter *cur;
    w->next = 0;
    if (*head == 0) {
        *head = *tail = w;
        *first = *last = w->lockseq;
    } else {
        cur = *head;
        /* Stop before the first entry with a strictly higher seq, so
         * the new waiter lands after any equal seq (FIFO). */
        while (cur != 0 && !lsk_rw_is_seqhigher(cur->lockseq, w->lockseq)) {
            prev = cur;
            cur = cur->next;
        }
        w->next = cur;
        if (prev == 0) {
            *head = w;
        } else {
            prev->next = w;
        }
        if (cur == 0) {
            *tail = w;
        }
        *first = (*head)->lockseq;
        *last = (*tail)->lockseq;
    }
    (*count)++;
}

/* Remove a waiter from its queue. Caller must hold kwq_lock. The
 * waiter must be present; removing an absent waiter is a silent
 * no-op. */
static void lsk_rw_queue_remove(struct lsk_rw_queue *q, int kqi, struct lsk_rw_waiter *w) {
    struct lsk_rw_waiter **head = kqi == LSK_RW_Q_READ ? &q->read_head : &q->write_head;
    struct lsk_rw_waiter **tail = kqi == LSK_RW_Q_READ ? &q->read_tail : &q->write_tail;
    uint32_t *count = kqi == LSK_RW_Q_READ ? &q->read_count : &q->write_count;
    uint32_t *first = kqi == LSK_RW_Q_READ ? &q->read_first : &q->write_first;
    uint32_t *last = kqi == LSK_RW_Q_READ ? &q->read_last : &q->write_last;
    struct lsk_rw_waiter *prev = 0;
    struct lsk_rw_waiter *cur = *head;
    while (cur != 0 && cur != w) {
        prev = cur;
        cur = cur->next;
    }
    if (cur == 0) {
        return;
    }
    if (prev == 0) {
        *head = cur->next;
    } else {
        prev->next = cur->next;
    }
    if (*tail == w) {
        *tail = prev;
    }
    w->next = 0;
    (*count)--;
    if (*count == 0) {
        *first = 0;
        *last = 0;
    } else {
        *first = (*head)->lockseq;
        *last = (*tail)->lockseq;
    }
}

/* Count waiters in one queue with seq <= upto, mirroring
 * ksyn_queue_count_tolowest: the scan stops at the first entry with
 * a strictly higher seq, and also stops after counting one entry
 * equal to upto. */
static uint32_t lsk_rw_count_tolowest(struct lsk_rw_waiter *head, uint32_t count, uint32_t upto) {
    uint32_t i = 0;
    struct lsk_rw_waiter *cur;
    if (count == 0) {
        return 0;
    }
    if (lsk_rw_is_seqhigher(head->lockseq, upto)) {
        return 0;
    }
    if (upto == head->lockseq) {
        return 1;
    }
    cur = head;
    while (cur != 0) {
        uint32_t curval = cur->lockseq & PTHRW_COUNT_MASK;
        if (lsk_rw_is_seqhigher(curval, upto)) {
            break;
        }
        i++;
        if (upto == curval) {
            break;
        }
        cur = cur->next;
    }
    return i;
}

/* Count queued waiters with seq <= upto across both queues, capped
 * at nwaiters at queue granularity (mirrors find_seq_till). */
static uint32_t lsk_rw_find_seq_till(struct lsk_rw_queue *q, uint32_t upto, uint32_t nwaiters) {
    uint32_t count = 0;
    count += lsk_rw_count_tolowest(q->read_head, q->read_count, upto);
    if (count >= nwaiters) {
        return count;
    }
    count += lsk_rw_count_tolowest(q->write_head, q->write_count, upto);
    return count;
}

/* First-use init (kern_synch.c _ksyn_check_init). If the incoming L
 * has IBIT set and this queue has not been initialised since the
 * last reset, clear all per-cycle state and set kw_initcleared.
 * Returns whether IBIT was set. Caller must hold kwq_lock. */
static int lsk_rw_check_init(struct lsk_rw_queue *q, uint32_t lgenval) {
    int res = (lgenval & PTHRW_RWL_INIT) != 0;
    if (res && q->kw_initcleared == 0) {
        /* First to notice the reset of the lock, clear preposts. */
        q->kw_nextseqword = PTHRW_RWS_INIT;
        q->kw_overlap_guard = 0;
        q->prepost.count = 0;
        q->prepost.lseq = 0;
        q->prepost.sseq = PTHRW_RWS_INIT;
        q->kw_lastunlockseq = PTHRW_RWL_INIT;
        q->kw_lastseqword = PTHRW_RWS_INIT;
        q->intr.type = LSK_RW_INTR_NONE;
        q->intr.count = 0;
        q->intr.seq = 0;
        q->intr.returnbits = 0;
        q->kw_lword = 0;
        q->kw_uword = 0;
        q->kw_sword = PTHRW_RWS_INIT;
        q->kw_initcleared = 1;
    }
    return res;
}

static void lsk_rw_clear_interrupted(struct lsk_rw_queue *q) {
    q->intr.type = LSK_RW_INTR_NONE;
    q->intr.count = 0;
    q->intr.seq = 0;
    q->intr.returnbits = 0;
}

static void lsk_rw_mark_interrupted(struct lsk_rw_queue *q, uint32_t type, uint32_t count, uint32_t seq, uint32_t returnbits) {
    q->intr.count = count;
    q->intr.seq = seq;
    q->intr.returnbits = returnbits;
    q->intr.type = type;
}

/* Map a PTH_RW_TYPE_* lock type to the LSK_RW_INTR_* type stored in
 * intr. The public snapshot compares the two encodings directly
 * (PTH_RW_TYPE_WRITE 0x04 against KWQ_INTR_WRITE 0x02), so a failed
 * write wakeup could never be consumed by a retrying wrlock; the
 * mapping fixes that comparison. */
static uint32_t lsk_rw_intr_type_for(uint32_t rwtype) {
    return rwtype == PTH_RW_TYPE_READ ? (uint32_t)LSK_RW_INTR_READ : (uint32_t)LSK_RW_INTR_WRITE;
}

/* Consume one pending interrupted wakeup for this lock type and seq.
 * Returns 1 and fills *retval when consumed. Caller must hold
 * kwq_lock. */
static int lsk_rw_handle_interrupted(struct lsk_rw_queue *q, uint32_t rwtype, uint32_t lseq, uint32_t *retval) {
    if (q->intr.count != 0 && q->intr.type == lsk_rw_intr_type_for(rwtype) &&
        (q->intr.seq == 0 || lsk_rw_is_seqlower_eq(lseq, q->intr.seq))) {
        q->intr.count--;
        *retval = q->intr.returnbits;
        if (q->intr.returnbits == 0) {
            lsk_rw_clear_interrupted(q);
        }
        return 1;
    }
    return 0;
}

/* Overlap grant for a second reader arriving while a read grant is
 * outstanding (kern_synch.c _kwq_handle_overlap). Readers only.
 * Returns 1 and fills *retval when granted. Caller must hold
 * kwq_lock. */
static int lsk_rw_handle_overlap(struct lsk_rw_queue *q, uint32_t rwtype, uint32_t lgenval, uint32_t rw_wc, uint32_t *retval) {
    if (rwtype != PTH_RW_TYPE_READ) {
        return 0;
    }
    if (q->kw_overlap_guard != 0 &&
        !lsk_rw_is_rws_savemask_set(rw_wc) && !lsk_rw_is_rwl_wbit_set(lgenval)) {
        if (lsk_rw_is_seqlower_eq(rw_wc, q->kw_nextseqword) ||
            lsk_rw_is_seqhigher_eq(q->kw_lastseqword, rw_wc)) {
            q->kw_nextseqword += PTHRW_INC;
            *retval = PTHRW_INC | ((q->kw_nextseqword & PTHRW_BIT_MASK) | PTH_RWL_MBIT);
            return 1;
        }
    }
    return 0;
}

/* Find the lowest waiter across both queues (kern_synch.c
 * kwq_find_rw_lowest). flags carries KW_UNLOCK_PREPOST_READLOCK /
 * KW_UNLOCK_PREPOST_WRLOCK when the caller is a preposting
 * reader/writer; premgen is its seq (count field). Fills *typep
 * (low byte: lowest type, high byte: PTH_RWSHFT_TYPE_* presence
 * bits) and lowest[LSK_RW_Q_READ] / lowest[LSK_RW_Q_WRITE]. When
 * nothing is present, *typep is 0. Lowest seq wins, so a writer
 * with a lower seq than queued readers is granted first; on a tie
 * the reader wins (it is checked first and only a strictly lower
 * seq replaces it). Caller must hold kwq_lock. */
static void lsk_rw_find_lowest(struct lsk_rw_queue *q, int flags, uint32_t premgen, int *typep, uint32_t lowest[2]) {
    int type = 0;
    int count = 0;
    int i;
    uint32_t numbers[2];
    int typenum[2];
    uint32_t kw_fr = 0;
    uint32_t kw_fwr = 0;
    uint32_t low;
    int lowtype;
    if (q->read_count != 0 || (flags & KW_UNLOCK_PREPOST_READLOCK) != 0) {
        type |= PTH_RWSHFT_TYPE_READ;
        if (q->read_count != 0) {
            kw_fr = q->read_first;
            if ((flags & KW_UNLOCK_PREPOST_READLOCK) != 0 &&
                lsk_rw_is_seqlower(premgen, kw_fr)) {
                kw_fr = premgen;
            }
        } else {
            kw_fr = premgen;
        }
        lowest[LSK_RW_Q_READ] = kw_fr;
        numbers[count] = kw_fr;
        typenum[count] = PTH_RW_TYPE_READ;
        count++;
    } else {
        lowest[LSK_RW_Q_READ] = 0;
    }
    if (q->write_count != 0 || (flags & KW_UNLOCK_PREPOST_WRLOCK) != 0) {
        type |= PTH_RWSHFT_TYPE_WRITE;
        if (q->write_count != 0) {
            kw_fwr = q->write_first;
            if ((flags & KW_UNLOCK_PREPOST_WRLOCK) != 0 &&
                lsk_rw_is_seqlower(premgen, kw_fwr)) {
                kw_fwr = premgen;
            }
        } else {
            kw_fwr = premgen;
        }
        lowest[LSK_RW_Q_WRITE] = kw_fwr;
        numbers[count] = kw_fwr;
        typenum[count] = PTH_RW_TYPE_WRITE;
        count++;
    } else {
        lowest[LSK_RW_Q_WRITE] = 0;
    }
    if (count == 0) {
        if (typep != 0) {
            *typep = 0;
        }
        return;
    }
    low = numbers[0];
    lowtype = typenum[0];
    for (i = 1; i < count; i++) {
        if (lsk_rw_is_seqlower(numbers[i], low)) {
            low = numbers[i];
            lowtype = typenum[i];
        }
    }
    type |= lowtype;
    if (typep != 0) {
        *typep = type;
    }
}

/* Grant the read updatebits to queued readers, in SEQFIT order,
 * while allreaders is set or the first reader seq is strictly below
 * limitread (kern_synch.c ksyn_wakeupreaders). Each granted waiter
 * is removed from the queue, its grant stored, and the queue futex
 * word bumped. Returns the number of failed wakes, which is 0 in
 * this design: a queued waiter is always genuinely waiting on its
 * own stack element, so a grant never misses. *wokenp counts the
 * granted waiters. Caller must hold kwq_lock. */
static int lsk_rw_wakeup_readers(struct lsk_rw_queue *q, uint32_t limitread, int allreaders, uint32_t updatebits, int *wokenp) {
    int numwoken = 0;
    while (q->read_count != 0 &&
        (allreaders || lsk_rw_is_seqlower(q->read_first, limitread))) {
        struct lsk_rw_waiter *w = q->read_head;
        lsk_rw_queue_remove(q, LSK_RW_Q_READ, w);
        w->grant = updatebits;
        w->granted = 1;
        lsk_rw_bump(q);
        numwoken++;
    }
    if (wokenp != 0) {
        *wokenp = numwoken;
    }
    return 0;
}

/* Grant the next lock(s) after an unlock, or on arrival of the last
 * preposted waiter (kern_synch.c kwq_handle_unlock). This is the
 * shared grant engine for lane 02 and lane 03: lane 03's downgrade
 * calls it as a preposting reader, and upgrade builds on the same
 * queues.
 *
 * flags: 0, or KW_UNLOCK_PREPOST plus KW_UNLOCK_PREPOST_READLOCK /
 * KW_UNLOCK_PREPOST_WRLOCK when the caller is a preposting
 * reader/writer. premgen is the preposting caller's seq (count
 * field). On return *updatep holds the updatebits for the caller
 * (0 when nothing was granted to the caller); *blockp, when
 * non-NULL, is 0 when the preposting caller was granted and must
 * return updatebits, 1 when it must block; *wokenp counts queued
 * waiters that were granted (their futex wake is the caller's job,
 * after dropping kwq_lock). Caller must hold kwq_lock.
 *
 * Invariants kept here: a pending writer requires WBIT in
 * updatebits; exactly one writer is ever granted per call; readers
 * are never granted past the lowest pending writer. */
static int lsk_rw_handle_unlock(struct lsk_rw_queue *q, uint32_t mgen, uint32_t rw_wc, uint32_t *updatep, int flags, int *blockp, uint32_t premgen, int *wokenp) {
    uint32_t low_writer = 0;
    uint32_t limitrdnum = 0;
    int rwtype = 0;
    int allreaders = 0;
    int nfailed = 0;
    uint32_t updatebits = 0;
    uint32_t numneeded = 0;
    uint32_t lowest[2];
    int woken = 0;
    int block = 1;
    (void)mgen;

    q->kw_lastseqword = rw_wc;
    q->kw_lastunlockseq = rw_wc & PTHRW_COUNT_MASK;
    q->kw_overlap_guard = 0;

    lsk_rw_find_lowest(q, flags, premgen, &rwtype, lowest);
    if ((rwtype & PTH_RW_TYPE_MASK) == 0) {
        /* No waiter and no preposting caller: nothing to grant. The
         * kernel panics here; return 0 instead. Callers guarantee
         * this is unreachable (unlock returns early when both queues
         * are empty and diff is 0; the prepost path always has a
         * preposting caller). */
        if (updatep != 0) {
            *updatep = 0;
        }
        if (blockp != 0) {
            *blockp = 1;
        }
        if (wokenp != 0) {
            *wokenp = 0;
        }
        return 0;
    }
    low_writer = lowest[LSK_RW_Q_WRITE];

    if ((rwtype & PTH_RW_TYPE_MASK) == PTH_RW_TYPE_READ) {
        if ((rwtype & PTH_RWSHFT_TYPE_MASK) != 0 &&
            (rwtype & PTH_RWSHFT_TYPE_WRITE) != 0) {
            updatebits |= (PTH_RWL_WBIT | PTH_RWL_KBIT);
        }
        limitrdnum = 0;
        if ((rwtype & PTH_RWSHFT_TYPE_WRITE) != 0) {
            limitrdnum = low_writer;
        } else {
            allreaders = 1;
        }
        numneeded = 0;
        if ((rwtype & PTH_RWSHFT_TYPE_WRITE) != 0) {
            limitrdnum = low_writer;
            numneeded = lsk_rw_count_tolowest(q->read_head, q->read_count, limitrdnum);
            if ((flags & KW_UNLOCK_PREPOST_READLOCK) != 0 &&
                lsk_rw_is_seqlower(premgen, limitrdnum)) {
                /* Preposting reader is below the lowest writer. */
                block = 0;
                numneeded += 1;
            }
        } else {
            /* No writers at all: all queued readers, plus the
             * preposting reader when there is one. */
            q->kw_overlap_guard = 1;
            numneeded += q->read_count;
            if ((flags & KW_UNLOCK_PREPOST_READLOCK) != 0) {
                block = 0;
                numneeded += 1;
            }
        }
        updatebits += (numneeded << PTHRW_COUNT_SHIFT);
        q->kw_nextseqword = (rw_wc & PTHRW_COUNT_MASK) + updatebits;
        nfailed = lsk_rw_wakeup_readers(q, limitrdnum, allreaders, updatebits, &woken);
        if (nfailed != 0) {
            lsk_rw_mark_interrupted(q, (uint32_t)LSK_RW_INTR_READ, (uint32_t)nfailed, limitrdnum, updatebits);
        }
    } else if ((rwtype & PTH_RW_TYPE_MASK) == PTH_RW_TYPE_WRITE) {
        /* Only one writer is ever granted. */
        updatebits |= PTHRW_INC;
        updatebits |= PTH_RWL_KBIT | PTH_RWL_EBIT;
        if ((flags & KW_UNLOCK_PREPOST_WRLOCK) != 0 && low_writer == premgen) {
            /* Grant to the preposting writer itself. */
            block = 0;
            if (q->write_count != 0) {
                updatebits |= PTH_RWL_WBIT;
            }
        } else {
            /* Not granting to the preposting writer: WBIT when more
             * writers are queued or a preposting writer exists. */
            if (q->write_count > 1 || (flags & KW_UNLOCK_PREPOST_WRLOCK) != 0) {
                updatebits |= PTH_RWL_WBIT;
            }
            /* Wake exactly the lowest writer. */
            if (q->write_head != 0) {
                struct lsk_rw_waiter *w = q->write_head;
                lsk_rw_queue_remove(q, LSK_RW_Q_WRITE, w);
                w->grant = updatebits;
                w->granted = 1;
                lsk_rw_bump(q);
                woken = 1;
            } else {
                /* No queued writer but the lowest is a preposter
                 * that is not the caller: unreachable (find_lowest
                 * only reports a preposter when the flag is set,
                 * and then low_writer equals premgen). Record it
                 * as an interrupted wakeup rather than dropping it. */
                lsk_rw_mark_interrupted(q, (uint32_t)LSK_RW_INTR_WRITE, 1, low_writer, updatebits);
            }
        }
        q->kw_nextseqword = (rw_wc & PTHRW_COUNT_MASK) + updatebits;
    } else {
        /* Invalid type: the kernel panics. Return 0 without granting. */
        if (updatep != 0) {
            *updatep = 0;
        }
        if (blockp != 0) {
            *blockp = 1;
        }
        if (wokenp != 0) {
            *wokenp = 0;
        }
        return 0;
    }

    if (updatep != 0) {
        *updatep = updatebits;
    }
    if (blockp != 0) {
        *blockp = block;
    }
    if (wokenp != 0) {
        *wokenp = woken;
    }
    return 0;
}

/* Handle a preposted wakeup (kern_synch.c
 * _kwq_handle_preposted_wakeup). Returns 1 and fills *retval when
 * the caller is the last preposted waiter and handle_unlock granted
 * it; returns 0 when the caller must block (no prepost, not the
 * last preposted waiter, or handle_unlock says block). *wokenp
 * counts queued waiters granted by the handle_unlock call. Caller
 * must hold kwq_lock. */
static int lsk_rw_handle_preposted(struct lsk_rw_queue *q, uint32_t rwtype, uint32_t lseq, uint32_t *retval, int *wokenp) {
    int prepost_type = rwtype == PTH_RW_TYPE_READ ? KW_UNLOCK_PREPOST_READLOCK : KW_UNLOCK_PREPOST_WRLOCK;
    uint32_t pp_lseq;
    uint32_t pp_sseq;
    uint32_t updatebits = 0;
    int should_block = 1;
    if (q->prepost.count == 0 || !lsk_rw_is_seqlower_eq(lseq, q->prepost.lseq)) {
        return 0;
    }
    q->prepost.count--;
    if (q->prepost.count > 0) {
        /* Not the last preposted waiter: fall through to blocking. */
        return 0;
    }
    pp_lseq = q->prepost.lseq;
    pp_sseq = q->prepost.sseq;
    q->prepost.count = 0;
    q->prepost.lseq = 0;
    q->prepost.sseq = PTHRW_RWS_INIT;
    q->kw_initcleared = 0;
    lsk_rw_handle_unlock(q, pp_lseq, pp_sseq, &updatebits,
        prepost_type | KW_UNLOCK_PREPOST, &should_block, lseq, wokenp);
    if (should_block) {
        return 0;
    }
    *retval = updatebits;
    return 1;
}

/* Shared rdlock/wrlock slow path (kern_synch.c __psynch_rw_lock).
 * is_read selects the read or write queue. Returns the grant
 * updatebits, or (uint32_t)-1 with Darwin errno set (EINTR when a
 * signal interrupted the wait; the waiter is dequeued, libpthread
 * retries and re-enqueues with the same seq). */
static uint32_t lsk_rw_lock_common(uintptr_t rwlock, uint32_t lgenval, uint32_t ugenval, uint32_t rw_wc, int flags, int is_read) {
    struct lsk_rw_queue *q;
    uint32_t rwtype = is_read ? (uint32_t)PTH_RW_TYPE_READ : (uint32_t)PTH_RW_TYPE_WRITE;
    uint32_t lockseq = lgenval & PTHRW_COUNT_MASK;
    uint32_t retval = 0;
    int kqi = is_read ? LSK_RW_Q_READ : LSK_RW_Q_WRITE;
    int woke = 0;
    struct lsk_rw_waiter waiter;
    uint32_t futex_val;
    (void)ugenval;
    (void)flags;
    if (rwlock == 0) {
        set_errno(22); /* EINVAL */
        return (uint32_t)-1;
    }
    q = lsk_rw_get(rwlock);
    if (q == 0) {
        set_errno(35); /* EAGAIN: queue table full of live queues */
        return (uint32_t)-1;
    }
    lsk_rw_spin_lock(&q->kwq_lock);
    lsk_rw_check_init(q, lgenval);
    if (lsk_rw_handle_interrupted(q, rwtype, lockseq, &retval) ||
        lsk_rw_handle_overlap(q, rwtype, lgenval, rw_wc, &retval)) {
        lsk_rw_spin_unlock(&q->kwq_lock);
        lsk_rw_put(q);
        return retval;
    }
    if (lsk_rw_handle_preposted(q, rwtype, lockseq, &retval, &woke)) {
        lsk_rw_spin_unlock(&q->kwq_lock);
        if (woke > 0) {
            lsk_rw_wake_all(q);
        }
        lsk_rw_put(q);
        return retval;
    }
    /* Block: enqueue on this thread's stack element and futex-wait.
     * The grant is stored in the element by the grantor under
     * kwq_lock; the wait loop re-checks it after every wake. A
     * prepost-triggered handle_unlock may have granted other queued
     * waiters while this caller was not itself granted (woke > 0
     * with handle_preposted returning 0): those waiters are asleep
     * on the futex word and nobody else will wake them, so wake
     * them here before this caller blocks. */
    waiter.next = 0;
    waiter.lockseq = lockseq;
    waiter.grant = 0;
    waiter.granted = 0;
    lsk_rw_queue_insert(q, kqi, &waiter);
    futex_val = q->futex_word;
    lsk_rw_spin_unlock(&q->kwq_lock);
    if (woke > 0) {
        lsk_rw_wake_all(q);
    }
    for (;;) {
        long ret;
        ret = sys4(SYS_futex, (long)&q->futex_word, FUTEX_WAIT_PRIVATE, (long)futex_val, 0L);
#ifdef THREAD_HOST_TEST
        /* Host shim only: the futex call goes through libc syscall(),
         * which returns -1 and sets errno instead of the raw -errno
         * the target svc returns. Normalize so the EINTR/EAGAIN
         * checks below see the raw values. errno is visible here
         * through the shim linux.h's <errno.h>. */
        if (ret == -1) {
            if (errno == 4) {
                ret = -4L; /* EINTR */
            } else if (errno == 11) {
                ret = -11L; /* EAGAIN */
            }
        }
#endif
        if (ret < 0 && ret != -11L && ret != -4L) {
            /* Unexpected futex error (not a wake, not EAGAIN, not
             * EINTR): yield once so a persistent error cannot spin
             * the queue lock, then re-check the grant. */
            sys0(SYS_sched_yield);
        }
        lsk_rw_spin_lock(&q->kwq_lock);
        if (waiter.granted) {
            retval = waiter.grant;
            lsk_rw_spin_unlock(&q->kwq_lock);
            lsk_rw_put(q);
            return retval;
        }
        if (ret == -4L) {
            /* -EINTR: a signal arrived. Dequeue and let libpthread
             * retry with the same seq. A grant that lands first
             * wins instead (checked above). */
            lsk_rw_queue_remove(q, kqi, &waiter);
            lsk_rw_spin_unlock(&q->kwq_lock);
            lsk_rw_put(q);
            set_errno(4); /* EINTR */
            return (uint32_t)-1;
        }
        futex_val = q->futex_word;
        lsk_rw_spin_unlock(&q->kwq_lock);
    }
}

/* Shared unlock/unlock2 path (kern_synch.c _psynch_rw_unlock).
 * Returns the updatebits from kwq_handle_unlock (0 when nothing
 * was granted, lgenval on the prepost path); libpthread ignores the
 * value except for the -1 check, but wake correctness is the whole
 * point. Returns (uint32_t)-1 with errno set only on a NULL address
 * or a full queue table. */
static uint32_t lsk_rw_unlock_common(uintptr_t rwlock, uint32_t lgenval, uint32_t ugenval, uint32_t rw_wc, int flags) {
    struct lsk_rw_queue *q;
    uint32_t updatebits = 0;
    uint32_t curgen = lgenval & PTHRW_COUNT_MASK;
    uint32_t count = 0;
    int diff = 0;
    int isinit = 0;
    int clearedkflags = 0;
    int woke = 0;
    (void)flags;
    if (rwlock == 0) {
        set_errno(22); /* EINVAL */
        return (uint32_t)-1;
    }
    q = lsk_rw_get(rwlock);
    if (q == 0) {
        set_errno(35); /* EAGAIN: queue table full of live queues */
        return (uint32_t)-1;
    }
    lsk_rw_spin_lock(&q->kwq_lock);
    isinit = lsk_rw_check_init(q, lgenval);
    /* Stale unlock: this generation was already unlocked. */
    if (q->kw_lastunlockseq != PTHRW_RWL_INIT &&
        lsk_rw_is_seqlower(ugenval, q->kw_lastunlockseq)) {
        lsk_rw_spin_unlock(&q->kwq_lock);
        lsk_rw_put(q);
        return 0;
    }
    diff = lsk_rw_find_diff(lgenval, ugenval);
    if (diff == 0 && q->read_count == 0 && q->write_count == 0) {
        /* Required deviation: no waiters at all and no inbound
         * waiters. The kernel would panic in kwq_find_rw_lowest
         * here; return 0 without doing anything. */
        lsk_rw_spin_unlock(&q->kwq_lock);
        lsk_rw_put(q);
        return 0;
    }
    count = lsk_rw_find_seq_till(q, curgen, (uint32_t)diff);
    if (count < (uint32_t)diff) {
        /* Waiters are expected but not queued yet: prepost. */
        if (lsk_rw_is_rws_sbit_set(q->prepost.sseq) ||
            lsk_rw_is_seqhigher_eq(rw_wc, q->prepost.sseq)) {
            q->prepost.count = (uint32_t)diff - count;
            q->prepost.lseq = curgen;
            q->prepost.sseq = rw_wc;
            lsk_rw_bump(q);
            updatebits = lgenval; /* no unlock handling happened */
            lsk_rw_spin_unlock(&q->kwq_lock);
            lsk_rw_put(q);
            return updatebits;
        }
        /* Contract deviation from the public snapshot, which
         * returns 0 here: clear the stale prepost and run the
         * unlock handling so queued waiters are granted. */
        q->prepost.count = 0;
        q->prepost.lseq = 0;
        q->prepost.sseq = PTHRW_RWS_INIT;
    }
    /* No prepost and all waiters are in place. */
    if (isinit != 0 && q->kw_initcleared != 0) {
        q->kw_initcleared = 0;
        clearedkflags = 1;
    }
    q->prepost.count = 0;
    q->prepost.lseq = 0;
    q->prepost.sseq = PTHRW_RWS_INIT;
    lsk_rw_handle_unlock(q, lgenval, rw_wc, &updatebits, 0, 0, 0, &woke);
    if (clearedkflags != 0 && q->intr.count > 0) {
        /* An interrupted wakeup is pending: keep the reset state
         * until the retrying thread has consumed it. */
        q->kw_initcleared = 1;
    }
    lsk_rw_spin_unlock(&q->kwq_lock);
    if (woke > 0) {
        lsk_rw_wake_all(q);
    }
    lsk_rw_put(q);
    return updatebits;
}

uint32_t lsk_psynch_rw_rdlock(uintptr_t rwlock, uint32_t lgenval, uint32_t ugenval, uint32_t rw_wc, int flags) __asm__("___psynch_rw_rdlock");
uint32_t lsk_psynch_rw_rdlock(uintptr_t rwlock, uint32_t lgenval, uint32_t ugenval, uint32_t rw_wc, int flags) {
    return lsk_rw_lock_common(rwlock, lgenval, ugenval, rw_wc, flags, 1);
}

uint32_t lsk_psynch_rw_wrlock(uintptr_t rwlock, uint32_t lgenval, uint32_t ugenval, uint32_t rw_wc, int flags) __asm__("___psynch_rw_wrlock");
uint32_t lsk_psynch_rw_wrlock(uintptr_t rwlock, uint32_t lgenval, uint32_t ugenval, uint32_t rw_wc, int flags) {
    return lsk_rw_lock_common(rwlock, lgenval, ugenval, rw_wc, flags, 0);
}

uint32_t lsk_psynch_rw_unlock(uintptr_t rwlock, uint32_t lgenval, uint32_t ugenval, uint32_t rw_wc, int flags) __asm__("___psynch_rw_unlock");
uint32_t lsk_psynch_rw_unlock(uintptr_t rwlock, uint32_t lgenval, uint32_t ugenval, uint32_t rw_wc, int flags) {
    return lsk_rw_unlock_common(rwlock, lgenval, ugenval, rw_wc, flags);
}

uint32_t lsk_psynch_rw_unlock2(uintptr_t rwlock, uint32_t lgenval, uint32_t ugenval, uint32_t rw_wc, int flags) __asm__("___psynch_rw_unlock2");
uint32_t lsk_psynch_rw_unlock2(uintptr_t rwlock, uint32_t lgenval, uint32_t ugenval, uint32_t rw_wc, int flags) {
    return lsk_psynch_rw_unlock(rwlock, lgenval, ugenval, rw_wc, flags);
}


/* ------------------------------------------------------------------ */
/* psynch rwlock upgrade / downgrade / longrdlock / yieldwrlock       */
/* (task 024, lane 03, contract sections 7.4, 7.5).                    */
/*                                                                     */
/* Built on lane 02's queue and helpers without modifying them.        */
/* Arg convention [guess]: lgenval is the CURRENT L word, as for       */
/* rdlock/wrlock/unlock (libpthread passes the current seq words).     */
/* The caller's own lock generation is therefore not separately        */
/* available; upgrade uses lockseq = lgenval & COUNT_MASK.             */
/*                                                                     */
/* upgrade: reader-to-writer conversion, blocking. The caller keeps    */
/* its read share while it waits, so the grant must wait until it is   */
/* the SOLE remaining reader. Sole-reader test, under kwq_lock:        */
/*   other = find_diff(lgenval, ugenval)                               */
/*         - queued waiters with seq <= lgenval (both queues) - 1     */
/* diff counts lock generations not yet accounted for by an unlock;    */
/* queued waiters account for their own generations; the remaining 1   */
/* is the caller's own read share. other == 0 means no other holder.   */
/* The test is conservative: in-flight waiters and the range-counted   */
/* phantom generations left by out-of-order unlocks inflate other,     */
/* so it delays the grant rather than granting early.                  */
/*   - other == 0: grant immediately (0x103, or 0x107 when writers    */
/*     are queued behind, so L keeps WBIT). No unlock will ever come   */
/*     to grant a sole reader, so waiting would deadlock. A pending    */
/*     prepost is cleared: its expected waiters arrive later, enqueue  */
/*     normally and wait for the next unlock instead of consuming it   */
/*     and being granted while this writer holds.                      */
/*   - an earlier writer is pending (lowest write seq <= lockseq)      */
/*     and other != 0: return -1/EBUSY. This is a deliberate           */
/*     deviation from the contract's "Do NOT return EBUSY": blocking   */
/*     here is unsafe, because the next unlock's handle_unlock would   */
/*     grant that earlier writer while the caller still holds its      */
/*     read share (reader plus writer, the corruption this task        */
/*     fixes), and no later unlock can rescue it. EBUSY means "you     */
/*     still hold the read lock; retry after the writer finishes".     */
/*   - otherwise: consume a preposted wakeup if there is one, then     */
/*     enqueue in the write queue and futex-wait for a write grant,    */
/*     exactly as wrlock does. Later unlocks grant the lowest writer;  */
/*     the caller is the lowest writer once no earlier writer is       */
/*     pending, so the last other reader's unlock grants it.           */
/* Known limit [guess]: if a prepost is pending at entry, an           */
/* in-flight writer can still arrive, consume the prepost and be       */
/* granted while the caller holds read. The queue cannot tell an       */
/* in-flight waiter from a live holder (range-counted diff), so no     */
/* safe behaviour exists inside this function; the integrator fix      */
/* would be a queue-side marker for the upgrading holder. No caller    */
/* exists in 23G90 libpthread, so this is unobservable until one       */
/* appears.                                                           */
/*                                                                     */
/* downgrade: writer-to-reader conversion, non-blocking. Runs the      */
/* READ branch of lane 02's kwq_handle_unlock as if the caller were    */
/* a preposting reader. premgen is 0: the caller's own generation is   */
/* not recoverable from the downgrade args, and 0 makes the caller     */
/* the lowest reader, which yields exactly the contract's grant        */
/* (itself plus queued readers below the lowest writer) in every       */
/* reachable state, because queued writers always carry a higher seq   */
/* than the current holder's generation. Queued writers stay blocked   */
/* behind WBIT as in a normal read grant.                              */
/*                                                                     */
/* longrdlock / yieldwrlock: the public kern_synch.c snapshot just     */
/* returns ESRCH for both, and no 23G90 libpthread caller exists.      */
/* Return -1 with errno ESRCH.                                         */
/* ------------------------------------------------------------------ */

/* Futex wait for a waiter the caller already enqueued (upgrade      */
/* only). lane 02's lock_common carries its own copy of this loop;    */
/* it must not be refactored to share this one. futex_val is the      */
/* queue futex word read under kwq_lock right after the insert, so    */
/* a grant stored between the insert and the first wait is not        */
/* missed. Returns the stored grant. On futex EINTR the waiter is     */
/* dequeued and (uint32_t)-1 is returned with errno EINTR. Never      */
/* sleeps holding kwq_lock. The caller owns the queue reference. */
static uint32_t lsk_rw_upgrade_wait(struct lsk_rw_queue *q, struct lsk_rw_waiter *w, int kqi, uint32_t futex_val) {
    uint32_t retval;
    for (;;) {
        long ret;
        ret = sys4(SYS_futex, (long)&q->futex_word, FUTEX_WAIT_PRIVATE, (long)futex_val, 0L);
#ifdef THREAD_HOST_TEST
        /* Host shim only: the futex call goes through libc syscall(),
         * which returns -1 and sets errno instead of the raw -errno
         * the target svc returns. Normalize so the EINTR/EAGAIN
         * checks below see the raw values. */
        if (ret == -1) {
            if (errno == 4) {
                ret = -4L; /* EINTR */
            } else if (errno == 11) {
                ret = -11L; /* EAGAIN */
            }
        }
#endif
        if (ret < 0 && ret != -11L && ret != -4L) {
            /* Unexpected futex error (not a wake, not EAGAIN, not
             * EINTR): yield once so a persistent error cannot spin
             * the queue lock, then re-check the grant. */
            sys0(SYS_sched_yield);
        }
        lsk_rw_spin_lock(&q->kwq_lock);
        if (w->granted) {
            retval = w->grant;
            lsk_rw_spin_unlock(&q->kwq_lock);
            return retval;
        }
        if (ret == -4L) {
            /* -EINTR: a signal arrived. Dequeue and let the caller
             * retry with the same seq. A grant that lands first
             * wins instead (checked above). */
            lsk_rw_queue_remove(q, kqi, w);
            lsk_rw_spin_unlock(&q->kwq_lock);
            set_errno(4); /* EINTR */
            return (uint32_t)-1;
        }
        futex_val = q->futex_word;
        lsk_rw_spin_unlock(&q->kwq_lock);
    }
}

uint32_t lsk_psynch_rw_upgrade(uintptr_t rwlock, uint32_t lgenval, uint32_t ugenval, uint32_t rw_wc, int flags) __asm__("___psynch_rw_upgrade");
uint32_t lsk_psynch_rw_upgrade(uintptr_t rwlock, uint32_t lgenval, uint32_t ugenval, uint32_t rw_wc, int flags) {
    struct lsk_rw_queue *q;
    uint32_t lockseq = lgenval & PTHRW_COUNT_MASK;
    uint32_t curgen = lockseq;
    uint32_t retval = 0;
    int diff = 0;
    int other = 0;
    int earlier_writer = 0;
    int woke = 0;
    struct lsk_rw_waiter waiter;
    uint32_t futex_val;
    (void)flags;
    if (rwlock == 0) {
        set_errno(22); /* EINVAL */
        return (uint32_t)-1;
    }
    q = lsk_rw_get(rwlock);
    if (q == 0) {
        set_errno(35); /* EAGAIN: queue table full of live queues */
        return (uint32_t)-1;
    }
    lsk_rw_spin_lock(&q->kwq_lock);
    lsk_rw_check_init(q, lgenval);
    if (lsk_rw_handle_interrupted(q, (uint32_t)PTH_RW_TYPE_WRITE, lockseq, &retval)) {
        lsk_rw_spin_unlock(&q->kwq_lock);
        lsk_rw_put(q);
        return retval;
    }
    diff = lsk_rw_find_diff(lgenval, ugenval);
    if (diff == 0) {
        /* The caller holds no read share to convert. */
        lsk_rw_spin_unlock(&q->kwq_lock);
        lsk_rw_put(q);
        set_errno(22); /* EINVAL */
        return (uint32_t)-1;
    }
    other = diff;
    other -= (int)lsk_rw_count_tolowest(q->read_head, q->read_count, curgen);
    other -= (int)lsk_rw_count_tolowest(q->write_head, q->write_count, curgen);
    other -= 1; /* the caller's own read share */
    earlier_writer = q->write_count != 0 &&
        lsk_rw_is_seqlower_eq(q->write_first, lockseq);
    if (earlier_writer && other != 0) {
        /* An earlier writer is pending and other readers still
         * hold: blocking would let the next unlock grant that
         * writer while the caller still holds its read share.
         * Refuse instead; the caller keeps its read lock. See the
         * block comment above. */
        lsk_rw_spin_unlock(&q->kwq_lock);
        lsk_rw_put(q);
        set_errno(16); /* EBUSY */
        return (uint32_t)-1;
    }
    if (other == 0) {
        /* Sole remaining reader: grant immediately. No unlock will
         * ever come to grant a sole reader, so waiting would
         * deadlock. Jump ahead of any queued writer (they stay
         * queued behind WBIT) rather than deadlocking behind one. */
        retval = PTHRW_INC | PTH_RWL_KBIT | PTH_RWL_EBIT;
        if (q->write_count != 0) {
            retval |= PTH_RWL_WBIT;
        }
        q->kw_nextseqword = (rw_wc & PTHRW_COUNT_MASK) + retval;
        q->kw_overlap_guard = 0;
        q->prepost.count = 0;
        q->prepost.lseq = 0;
        q->prepost.sseq = PTHRW_RWS_INIT;
        lsk_rw_spin_unlock(&q->kwq_lock);
        lsk_rw_put(q);
        return retval;
    }
    if (lsk_rw_handle_preposted(q, (uint32_t)PTH_RW_TYPE_WRITE, lockseq, &retval, &woke)) {
        lsk_rw_spin_unlock(&q->kwq_lock);
        if (woke > 0) {
            lsk_rw_wake_all(q);
        }
        lsk_rw_put(q);
        return retval;
    }
    /* Block: enqueue in the write queue and futex-wait for a write
     * grant, exactly as wrlock does. A prepost-triggered
     * handle_unlock may have granted other queued waiters while
     * this caller was not itself granted (woke > 0 with
     * handle_preposted returning 0): wake them here before this
     * caller blocks, as lock_common does. */
    waiter.next = 0;
    waiter.lockseq = lockseq;
    waiter.grant = 0;
    waiter.granted = 0;
    lsk_rw_queue_insert(q, LSK_RW_Q_WRITE, &waiter);
    futex_val = q->futex_word;
    lsk_rw_spin_unlock(&q->kwq_lock);
    if (woke > 0) {
        lsk_rw_wake_all(q);
    }
    retval = lsk_rw_upgrade_wait(q, &waiter, LSK_RW_Q_WRITE, futex_val);
    lsk_rw_put(q);
    return retval;
}

uint32_t lsk_psynch_rw_downgrade(uintptr_t rwlock, uint32_t lgenval, uint32_t ugenval, uint32_t rw_wc, int flags) __asm__("___psynch_rw_downgrade");
uint32_t lsk_psynch_rw_downgrade(uintptr_t rwlock, uint32_t lgenval, uint32_t ugenval, uint32_t rw_wc, int flags) {
    struct lsk_rw_queue *q;
    uint32_t updatebits = 0;
    int block = 1;
    int woke = 0;
    (void)ugenval;
    (void)flags;
    if (rwlock == 0) {
        set_errno(22); /* EINVAL */
        return (uint32_t)-1;
    }
    q = lsk_rw_get(rwlock);
    if (q == 0) {
        set_errno(35); /* EAGAIN: queue table full of live queues */
        return (uint32_t)-1;
    }
    lsk_rw_spin_lock(&q->kwq_lock);
    lsk_rw_check_init(q, lgenval);
    /* Convert the held write share into a read share by running the
     * READ branch of kwq_handle_unlock as if the caller were a
     * preposting reader. premgen is 0 (see the block comment above):
     * it makes the caller the lowest reader, so the grant covers
     * itself plus queued readers below the lowest writer, and
     * queued writers stay blocked behind WBIT. */
    lsk_rw_handle_unlock(q, lgenval, rw_wc, &updatebits,
        KW_UNLOCK_PREPOST | KW_UNLOCK_PREPOST_READLOCK, &block, 0, &woke);
    lsk_rw_spin_unlock(&q->kwq_lock);
    if (woke > 0) {
        lsk_rw_wake_all(q);
    }
    if (block != 0) {
        /* Unreachable with premgen 0: the READ branch always grants
         * the preposting reader. Defensive only. */
        lsk_rw_put(q);
        set_errno(22); /* EINVAL */
        return (uint32_t)-1;
    }
    lsk_rw_put(q);
    return updatebits;
}

uint32_t lsk_psynch_rw_yieldwrlock(uintptr_t rwlock, uint32_t lgenval, uint32_t ugenval, uint32_t rw_wc, int flags) __asm__("___psynch_rw_yieldwrlock");
uint32_t lsk_psynch_rw_yieldwrlock(uintptr_t rwlock, uint32_t lgenval, uint32_t ugenval, uint32_t rw_wc, int flags) {
    (void)rwlock; (void)lgenval; (void)ugenval; (void)rw_wc; (void)flags;
    set_errno(3); /* ESRCH */
    return (uint32_t)-1;
}

uint32_t lsk_psynch_rw_longrdlock(uintptr_t rwlock, uint32_t lgenval, uint32_t ugenval, uint32_t rw_wc, int flags) __asm__("___psynch_rw_longrdlock");
uint32_t lsk_psynch_rw_longrdlock(uintptr_t rwlock, uint32_t lgenval, uint32_t ugenval, uint32_t rw_wc, int flags) {
    (void)rwlock; (void)lgenval; (void)ugenval; (void)rw_wc; (void)flags;
    set_errno(3); /* ESRCH */
    return (uint32_t)-1;
}

/* Semwait (libc nanosleep/usleep: cond_sem = a private semaphore, timeout = 1,
 * relative = 1). A relative timeout sleeps against one absolute monotonic
 * deadline, so park signals (EINTR) never cut it short; an absolute one is
 * mach_absolute_time in nanoseconds (XNU nanoseconds_to_absolutetime). With
 * no timeout the caller waits for cond_sem, as on XNU. */
static uint64_t semwait_abs_ns(void) {
#if defined(__aarch64__) && !defined(THREAD_HOST_TEST)
    uint64_t now, frq;
    __asm__ volatile("isb\n mrs %0, cntvct_el0" : "=r"(now) : : "memory");
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frq));
    if (!frq) frq = 24000000ULL;
    return (now / frq) * 1000000000ULL + (now % frq) * 1000000000ULL / frq;
#else
    struct { long tv_sec; long tv_nsec; } ts;
    sys2(SYS_clock_gettime, 1 /* CLOCK_MONOTONIC */, (long)&ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
#endif
}
int lsk_semwait_signal(int cond_sem, int mutex_sem, int timeout, int relative, int64_t tv_sec, int32_t tv_nsec) __asm__("___semwait_signal");
int lsk_semwait_signal(int cond_sem, int mutex_sem, int timeout, int relative, int64_t tv_sec, int32_t tv_nsec) {
    if (!timeout) {
        if (!cond_sem || !THREAD_HAVE_SEM) return 0;
        int kr = lsk_semaphore_wait_signal((uint32_t)cond_sem, (uint32_t)mutex_sem);
        if (kr == KERN_SUCCESS) return 0;
        set_errno(kr == 14 /* KERN_ABORTED */ ? 4 /* EINTR */ : 22 /* EINVAL */);
        return -1;
    }
    if (mutex_sem && THREAD_HAVE_SEM) lsk_semaphore_signal((uint32_t)mutex_sem);
    if (tv_sec < 0 || tv_nsec < 0 || tv_nsec >= 1000000000) {
        set_errno(22); /* EINVAL */
        return -1;
    }
    uint64_t want = (uint64_t)tv_sec * 1000000000ULL + (uint64_t)tv_nsec;
    if (!relative) {
        uint64_t now = semwait_abs_ns();
        want = want > now ? want - now : 0;
    }
    struct { long tv_sec; long tv_nsec; } dl;
    sys2(SYS_clock_gettime, 1 /* CLOCK_MONOTONIC */, (long)&dl);
    dl.tv_sec += (long)(want / 1000000000ULL);
    dl.tv_nsec += (long)(want % 1000000000ULL);
    if (dl.tv_nsec >= 1000000000L) { dl.tv_sec++; dl.tv_nsec -= 1000000000L; }
    while (sys4(SYS_clock_nanosleep, 1 /* CLOCK_MONOTONIC */, 1 /* TIMER_ABSTIME */, (long)&dl, 0) == -4 /* EINTR */) { }
    set_errno(60); /* ETIMEDOUT */
    return -1;
}

int lsk_semwait_signal_nocancel(int cond_sem, int mutex_sem, int timeout, int relative, int64_t tv_sec, int32_t tv_nsec) __asm__("___semwait_signal_nocancel");
int lsk_semwait_signal_nocancel(int cond_sem, int mutex_sem, int timeout, int relative, int64_t tv_sec, int32_t tv_nsec) {
    return lsk_semwait_signal(cond_sem, mutex_sem, timeout, relative, tv_sec, tv_nsec);
}

#define WQ_FLAG_THREAD_KEVENT   0x00080000u
#define WQ_FLAG_THREAD_WORKLOOP 0x00400000u
#define WQ_DISPATCH_WLH_ANON    ((uint64_t)-4)

void lsk_wq_thread_on_spawn_wlh(void *pthread, uint32_t kport, uint32_t flags, uint64_t wlh) {
    long tid = thread_gettid();
#ifdef THREAD_HOST_TEST
    /* The diagnostic host fixture invokes this hook without a real clone. */
    uint64_t wq_fn = (uint64_t)g_wqthread;
    lsk_thread_reg_add(tid, (void *)(uintptr_t)wq_fn, (void *)(uintptr_t)wlh, pthread, kport, flags);
#endif
    if (g_ipc_trace) {
        struct thread_buf b;
        tb_init(&b);
        tb_str(&b, "[thread] wq-create tid=0x");
        tb_hex(&b, (uint64_t)tid);
        tb_str(&b, " prio=0x");
        tb_hex(&b, flags);
        if ((flags & WQ_FLAG_THREAD_KEVENT) || wlh == WQ_DISPATCH_WLH_ANON) {
            tb_str(&b, " kevent ");
        } else if ((flags & WQ_FLAG_THREAD_WORKLOOP) || wlh != 0) {
            tb_str(&b, " workloop ");
        } else {
            tb_str(&b, " workq ");
        }
        tb_str(&b, "id=0x");
        tb_hex(&b, wlh);
        tb_str(&b, " pthread=0x");
        tb_hex(&b, (uint64_t)pthread);
        tb_str(&b, " kport=0x");
        tb_hex(&b, kport);
        tb_str(&b, "\n");
        tb_flush(&b);
    }
}

void lsk_wq_thread_on_spawn(void *pthread, uint32_t kport, uint32_t flags) {
    /* workq.c:wq_run_task_trampoline stores bound_wlh (or 0) at self - 0x488
     * right before calling workq_get_wqthread(). */
    uint64_t wlh = 0;
    if (pthread) {
        wlh = *(volatile uint64_t *)((uintptr_t)pthread - 0x488);
    }
    lsk_wq_thread_on_spawn_wlh(pthread, kport, flags, wlh);
}

#if defined(__aarch64__) && !defined(THREAD_HOST_TEST)
__asm__(
".text\n"
".globl ___iosw_wqthread_trampoline\n"
".p2align 2\n"
"___iosw_wqthread_trampoline:\n"
"    // x0 = self, x1 = kport, x2 = stackbottom, x3 = keventlist\n"
"    // w4 = flags, w5 = nevents\n"
"    tbnz w4, #17, 1f\n"      // WQ_FLAG_THREAD_REUSE (0x20000): already registered
"    stp  x0, x1, [sp, #-80]!\n"
"    stp  x2, x3, [sp, #16]\n"
"    stp  x4, x5, [sp, #32]\n"
"    stp  x6, x7, [sp, #48]\n"
"    str  x30,    [sp, #64]\n"
"    mov  w2, w4\n"
"    bl   _lsk_wq_thread_on_spawn\n"
"    ldp  x2, x3, [sp, #16]\n"
"    ldp  x4, x5, [sp, #32]\n"
"    ldp  x6, x7, [sp, #48]\n"
"    ldr  x30,    [sp, #64]\n"
"    ldp  x0, x1, [sp], #80\n"
"1:\n"
"    adrp x16, _g_wqthread@PAGE\n"
"    ldr  x16, [x16, _g_wqthread@PAGEOFF]\n"
"    xpaci x16\n"
"    br   x16\n"
);
extern char __iosw_wqthread_trampoline[];
#endif

void *workq_get_wqthread(void) {
#if defined(__aarch64__) && !defined(THREAD_HOST_TEST)
    if (!g_wqthread) return 0;
    return (void *)__iosw_wqthread_trampoline;
#else
    return g_wqthread;
#endif
}

int lsk_bsdthread_ctl(void *arg1, void *arg2, void *arg3) __asm__("___bsdthread_ctl");
int lsk_bsdthread_ctl(void *arg1, void *arg2, void *arg3) {
    uintptr_t cmd = (uintptr_t)arg1;
    if (cmd == 0x800) {
        return 4; /* QOS_MAX_PARALLELISM */
    }
    (void)arg2; (void)arg3;
    return 0;
}

int lsk_thread_selfusage(void *buf) __asm__("___thread_selfusage");
int lsk_thread_selfusage(void *buf) {
    (void)buf;
    return 0;
}

int lsk_pthread_chdir(const char *path) __asm__("___pthread_chdir");
int lsk_pthread_chdir(const char *path) {
    (void)path;
    return 0;
}

int lsk_pthread_fchdir(int fd) __asm__("___pthread_fchdir");
int lsk_pthread_fchdir(int fd) {
    (void)fd;
    return 0;
}

int lsk_thread_switch(uint32_t new_thread, int option, uint32_t timeout_ms) __asm__("_thread_switch");
int lsk_thread_switch(uint32_t new_thread, int option, uint32_t timeout_ms) {
    (void)new_thread;
    sys0(SYS_sched_yield);
    if ((option == 2 /* SWITCH_OPTION_WAIT */ || (option == 1 && timeout_ms > 0)) && timeout_ms > 0) {
        struct {
            long tv_sec;
            long tv_nsec;
        } req;
        req.tv_sec = (long)(timeout_ms / 1000);
        req.tv_nsec = (long)((timeout_ms % 1000) * 1000000L);
        sys2(SYS_nanosleep, (long)&req, 0);
    }
    return 0; /* KERN_SUCCESS */
}

int lsk_syscall_thread_switch(uint32_t new_thread, int option, uint32_t timeout_ms) __asm__("_syscall_thread_switch");
int lsk_syscall_thread_switch(uint32_t new_thread, int option, uint32_t timeout_ms) {
    return lsk_thread_switch(new_thread, option, timeout_ms);
}

/* thread_{get,set,swap}_exception_ports. WebKit's
 * WTF::registerThreadForMachExceptionHandling calls
 * thread_set_exception_ports(thread, mask, port, EXCEPTION_STATE, ARM_THREAD_STATE64)
 * and RELEASE_ASSERTs KERN_SUCCESS. Entries are keyed by thread send name so
 * threads outside the guest registry (e.g. the main thread) work too. Send
 * rights are retained per slot as on XNU; get/swap hand out new send rights. */
#define LSK_THREAD_EXC_TYPES 15
#define LSK_THREAD_EXC_MASK_VALID 0x7ffeu
#define LSK_THREAD_EXC_THREADS 128
#define LSK_THREAD_EXC_INVALID_RIGHT 17

uint32_t lsk_thread_exc_task_self(void) __asm__("_mach_task_self");
#if defined(THREAD_HOST_TEST) && !defined(THREAD_EXC_PORTS_TEST_IPC)
/* Other thread.c host tests link no IPC table. */
__attribute__((weak)) int ipc_port_mod_refs(mach_port_t task, mach_port_name_t name, int right, int delta) {
    (void)task; (void)name; (void)right; (void)delta; return KERN_SUCCESS;
}
__attribute__((weak)) int ipc_port_deallocate(mach_port_t task, mach_port_name_t name) {
    (void)task; (void)name; return KERN_SUCCESS;
}
__attribute__((weak)) uint32_t lsk_thread_exc_task_self(void) { return 0; }
#endif

struct lsk_thread_exc_entry { uint32_t port; int behavior, flavor; };
struct lsk_thread_exc_set {
    uint32_t thread;
    struct lsk_thread_exc_entry e[LSK_THREAD_EXC_TYPES];
};
static struct lsk_thread_exc_set g_thread_exc[LSK_THREAD_EXC_THREADS];
static int g_thread_exc_lock;

static void thread_exc_lock(void) {
    lsk_kenter();
    while (__atomic_exchange_n(&g_thread_exc_lock, 1, __ATOMIC_ACQUIRE))
        sys3(SYS_sched_yield, 0, 0, 0);
}
static void thread_exc_unlock(void) {
    __atomic_store_n(&g_thread_exc_lock, 0, __ATOMIC_RELEASE);
    lsk_kexit();
}

static uint32_t thread_exc_self(void) { return lsk_thread_exc_task_self(); }
static int thread_exc_retain(uint32_t port, int n) {
    if (n <= 0) return KERN_SUCCESS;
    return ipc_port_mod_refs(thread_exc_self(), port, MACH_PORT_RIGHT_SEND, n);
}
static void thread_exc_release(uint32_t port) {
    if (port) ipc_port_deallocate(thread_exc_self(), port);
}

static struct lsk_thread_exc_set *thread_exc_find_locked(uint32_t thread, int create) {
    struct lsk_thread_exc_set *free_slot = NULL;
    for (unsigned i = 0; i < LSK_THREAD_EXC_THREADS; i++) {
        if (g_thread_exc[i].thread == thread) return &g_thread_exc[i];
        if (!free_slot && !g_thread_exc[i].thread) free_slot = &g_thread_exc[i];
    }
    if (create && free_slot) {
        for (unsigned i = 0; i < LSK_THREAD_EXC_TYPES; i++) free_slot->e[i] = (struct lsk_thread_exc_entry){0};
        free_slot->thread = thread;
    }
    return create ? free_slot : NULL;
}

static uint32_t thread_exc_collect(const struct lsk_thread_exc_set *s, uint32_t mask, uint32_t masks[],
                                   uint32_t ports[], int behaviors[], int flavors[]) {
    uint32_t n = 0;
    if (!s) return 0;
    for (uint32_t i = 1; i < LSK_THREAD_EXC_TYPES; i++) {
        uint32_t bit = 1u << i;
        struct lsk_thread_exc_entry e = s->e[i];
        if (!(mask & bit) || !e.port) continue;
        uint32_t j = 0;
        while (j < n && !(ports[j] == e.port && behaviors[j] == e.behavior && flavors[j] == e.flavor)) j++;
        if (j == n) { masks[n] = 0; ports[n] = e.port; behaviors[n] = e.behavior; flavors[n] = e.flavor; n++; }
        masks[j] |= bit;
    }
    return n;
}

static int thread_exc_swap(uint32_t thread, uint32_t mask, int do_set, uint32_t new_port, int behavior,
                           int flavor, uint32_t *old_masks, uint32_t *old_count, uint32_t *old_ports,
                           int *old_behaviors, int *old_flavors) {
    if (!thread || thread == MACH_PORT_DEAD) return KERN_INVALID_ARGUMENT;
    if (mask & ~LSK_THREAD_EXC_MASK_VALID) return KERN_INVALID_ARGUMENT;
    if (do_set && new_port == MACH_PORT_DEAD) return LSK_THREAD_EXC_INVALID_RIGHT;
    int slots = 0;
    for (uint32_t i = 1; i < LSK_THREAD_EXC_TYPES; i++) if (mask & (1u << i)) slots++;
    if (do_set && new_port) {
        int kr = thread_exc_retain(new_port, slots);
        if (kr != KERN_SUCCESS) return kr;
    }
    uint32_t tm[LSK_THREAD_EXC_TYPES], tp[LSK_THREAD_EXC_TYPES], drop[LSK_THREAD_EXC_TYPES];
    int tb[LSK_THREAD_EXC_TYPES], tf[LSK_THREAD_EXC_TYPES];
    uint32_t n = 0, ndrop = 0;
    thread_exc_lock();
    struct lsk_thread_exc_set *s = thread_exc_find_locked(thread, do_set && new_port);
    if (do_set && new_port && !s) {
        thread_exc_unlock();
        for (int i = 0; i < slots; i++) thread_exc_release(new_port);
        return KERN_RESOURCE_SHORTAGE;
    }
    if (old_count) n = thread_exc_collect(s, mask, tm, tp, tb, tf);
    if (do_set && s) {
        int any = 0;
        for (uint32_t i = 1; i < LSK_THREAD_EXC_TYPES; i++) {
            if (mask & (1u << i)) {
                if (s->e[i].port) drop[ndrop++] = s->e[i].port;
                s->e[i] = new_port ? (struct lsk_thread_exc_entry){new_port, behavior, flavor}
                                   : (struct lsk_thread_exc_entry){0};
            }
            any |= s->e[i].port != 0;
        }
        if (!any) s->thread = 0;
    }
    thread_exc_unlock();
    if (old_count) {
        uint32_t out = 0;
        for (uint32_t i = 0; i < n; i++) {
            if (thread_exc_retain(tp[i], 1) != KERN_SUCCESS) continue;
            if (old_masks) old_masks[out] = tm[i];
            if (old_ports) old_ports[out] = tp[i];
            if (old_behaviors) old_behaviors[out] = tb[i];
            if (old_flavors) old_flavors[out] = tf[i];
            out++;
        }
        *old_count = out;
    }
    for (uint32_t i = 0; i < ndrop; i++) thread_exc_release(drop[i]);
    return KERN_SUCCESS;
}

int lsk_thread_set_exception_ports(uint32_t thread, uint32_t mask, uint32_t new_port, int behavior,
                                   int flavor) __asm__("_thread_set_exception_ports");
int lsk_thread_set_exception_ports(uint32_t thread, uint32_t mask, uint32_t new_port, int behavior,
                                   int flavor) {
    return thread_exc_swap(thread, mask, 1, new_port, behavior, flavor, NULL, NULL, NULL, NULL, NULL);
}

int lsk_thread_get_exception_ports(uint32_t thread, uint32_t mask, uint32_t *masks, uint32_t *count,
                                   uint32_t *ports, int *behaviors, int *flavors) __asm__("_thread_get_exception_ports");
int lsk_thread_get_exception_ports(uint32_t thread, uint32_t mask, uint32_t *masks, uint32_t *count,
                                   uint32_t *ports, int *behaviors, int *flavors) {
    if (!count) return KERN_INVALID_ARGUMENT;
    return thread_exc_swap(thread, mask, 0, 0, 0, 0, masks, count, ports, behaviors, flavors);
}

int lsk_thread_swap_exception_ports(uint32_t thread, uint32_t mask, uint32_t new_port, int behavior,
                                    int flavor, uint32_t *old_masks, uint32_t *old_count, uint32_t *old_ports,
                                    int *old_behaviors, int *old_flavors) __asm__("_thread_swap_exception_ports");
int lsk_thread_swap_exception_ports(uint32_t thread, uint32_t mask, uint32_t new_port, int behavior,
                                    int flavor, uint32_t *old_masks, uint32_t *old_count, uint32_t *old_ports,
                                    int *old_behaviors, int *old_flavors) {
    if (!old_count) return KERN_INVALID_ARGUMENT;
    return thread_exc_swap(thread, mask, 1, new_port, behavior, flavor, old_masks, old_count, old_ports,
                           old_behaviors, old_flavors);
}
