/*
 * guest_signal.c: Darwin signal delivery to guest handlers.
 *
 * Opt-in (IOSWINE_GUEST_SIGNALS=1). The Linux handler that receives a
 * signal (lsk's crash handler for the signals lsk owns, lsk_guest_signal_entry
 * for the others) builds a Darwin siginfo + ucontext + arm64 mcontext on its
 * own stack, calls the guest's handler there, and copies the handler's
 * register and mask changes back into the Linux ucontext before
 * rt_sigreturn.
 *
 * Async-signal safe: no locks, no allocation. Freestanding C.
 */
#include "guest_signal.h"
#include "lsk_klock.h"

#ifdef GUEST_SIGNAL_HOST_TEST
#include <sys/syscall.h>
#include <unistd.h>
extern int *__errno_location(void); /* lsk's errno.h shadows the host one */
static long gs_sys(long n, long a, long b, long c, long d) {
    long r = syscall(n, a, b, c, d);
    return r < 0 ? -(long)*__errno_location() : r;
}
#else
#include "linux.h"
#define gs_sys(n, a, b, c, d) sys4(n, a, b, c, d)
#endif

#ifdef GUEST_SIGNAL_HOST_TEST
#define GS_NR_RT_SIGACTION   SYS_rt_sigaction
#define GS_NR_RT_SIGPROCMASK SYS_rt_sigprocmask
#define GS_NR_TGKILL         SYS_tgkill
#define GS_NR_GETPID         SYS_getpid
#define GS_NR_GETTID         SYS_gettid
#define GS_NR_SIGALTSTACK    SYS_sigaltstack
#else
#define GS_NR_RT_SIGACTION   134
#define GS_NR_RT_SIGPROCMASK 135
#define GS_NR_TGKILL         131
#define GS_NR_GETPID         172
#define GS_NR_GETTID         178
#define GS_NR_SIGALTSTACK    132
#endif

int g_lsk_guest_signals;

void lsk_guest_signals_init(int enabled) { g_lsk_guest_signals = enabled; }

/* bsd.c: the sigaction shadow, read without its lock (a handler may have
 * interrupted the writer). Returns 0 for an out-of-range signal. */
int lsk_sig_guest_action(int dsig, uintptr_t *handler, uint32_t *mask, int32_t *flags);
void lsk_sig_guest_reset(int dsig);
/* thread.c: lock-free check that tid is a registered guest thread. */
int lsk_thread_tid_is_guest(long tid);

/* Darwin -> Linux arm64. EMT (7) and INFO (29) have no Linux signal. */
static const uint8_t gs_d2l[32] = {
    0, 1, 2, 3, 4, 5, 6, 0 /*EMT*/, 8, 9, 7 /*BUS*/, 11, 31 /*SYS*/, 13, 14, 15,
    23 /*URG*/, 19 /*STOP*/, 20 /*TSTP*/, 18 /*CONT*/, 17 /*CHLD*/, 21, 22, 29 /*IO*/,
    24, 25, 26, 27, 28 /*WINCH*/, 0 /*INFO*/, 10 /*USR1*/, 12 /*USR2*/
};

int lsk_sig_d2l(int dsig) { return dsig > 0 && dsig < 32 ? gs_d2l[dsig] : 0; }

int lsk_sig_l2d(int lsig) {
    if (lsig <= 0 || lsig >= 32) return 0;
    for (int d = 1; d < 32; d++)
        if (gs_d2l[d] == lsig) return d;
    return 0; /* SIGSTKFLT 16, SIGPWR 30 */
}

static uint64_t gs_d2l_set(uint32_t d) {
    uint64_t l = 0;
    for (int i = 1; i < 32; i++)
        if ((d & (1u << (i - 1))) && gs_d2l[i]) l |= 1ULL << (gs_d2l[i] - 1);
    return l;
}

static uint32_t gs_l2d_set(uint64_t l) {
    uint32_t d = 0;
    for (int i = 1; i < 32; i++)
        if (gs_d2l[i] && (l & (1ULL << (gs_d2l[i] - 1)))) d |= 1u << (i - 1);
    return d;
}

/* Signals lsk or the loader handle themselves: synchronous faults and
 * SIGABRT (crash report), SIGQUIT/SIGUSR2 (dumps), SIGSYS (Darwin syscall
 * trap). Guest handlers for the fault signals run from the crash handler. */
static int gs_lsk_owned(int lsig) {
    return lsig == 3 || lsig == 4 || lsig == 5 || lsig == 6 || lsig == 7 ||
           lsig == 11 || lsig == 12 || lsig == 31;
}

/* Never blocked while guest code runs: synchronous faults (a blocked one is
 * a silent kill), the dump and seccomp signals, and the suspend signal. */
#define GS_NEVER_BLOCK ((1ULL << 2) | (1ULL << 3) | (1ULL << 4) | (1ULL << 6) | (1ULL << 7) | \
                        (1ULL << 10) | (1ULL << 11) | (1ULL << 30) | (1ULL << 41))

/* Darwin sigaction flags. */
#define D_SA_ONSTACK   0x0001
#define D_SA_RESTART   0x0002
#define D_SA_RESETHAND 0x0004
#define D_SA_NOCLDSTOP 0x0008
#define D_SA_NODEFER   0x0010
#define D_SA_NOCLDWAIT 0x0020
/* Linux. */
#define L_SA_NOCLDSTOP 0x00000001UL
#define L_SA_NOCLDWAIT 0x00000002UL
#define L_SA_SIGINFO   0x00000004UL
#define L_SA_RESTORER  0x04000000UL
#define L_SA_ONSTACK   0x08000000UL
#define L_SA_RESTART   0x10000000UL
#define L_SA_NODEFER   0x40000000UL

static uint32_t gs_rd32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
static uint64_t gs_rd64(const uint8_t *p) { return (uint64_t)gs_rd32(p) | (uint64_t)gs_rd32(p + 4) << 32; }
static void gs_wr32(uint8_t *p, uint32_t v) {
    for (unsigned i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i));
}
static void gs_wr64(uint8_t *p, uint64_t v) { gs_wr32(p, (uint32_t)v); gs_wr32(p + 4, (uint32_t)(v >> 32)); }
static void gs_zero(void *p, size_t n) {
    uint8_t *d = (uint8_t *)p;
    for (size_t i = 0; i < n; i++) d[i] = 0;
}

static uint64_t gs_strip(uint64_t v) {
#if defined(__aarch64__) && !defined(GUEST_SIGNAL_HOST_TEST)
    __asm__ volatile("xpaci %0" : "+r"(v));
#endif
    return v;
}

int lsk_sig_code_l2d(int dsig, int lcode) {
    switch (lcode) {
    case 0: case -6: return 0x10001; /* SI_USER (kill), SI_TKILL (pthread_kill) */
    case -1: return 0x10002;         /* SI_QUEUE */
    case -2: return 0x10003;         /* SI_TIMER */
    case -3: return 0x10005;         /* SI_MESGQ */
    case -4: return 0x10004;         /* SI_ASYNCIO */
    }
    if (lcode <= 0 || lcode >= 0x80) return 0; /* SI_KERNEL and others */
    switch (dsig) {
    case 4: { /* SIGILL: Linux ILLOPC ILLOPN ILLADR ILLTRP PRVOPC PRVREG COPROC BADSTK */
        static const uint8_t m[9] = {0, 1, 4, 5, 2, 3, 6, 7, 8};
        return lcode < 9 ? m[lcode] : 0;
    }
    case 8: { /* SIGFPE: Linux INTDIV INTOVF FLTDIV FLTOVF FLTUND FLTRES FLTINV FLTSUB */
        static const uint8_t m[9] = {0, 7, 8, 1, 2, 3, 4, 5, 6};
        return lcode < 9 ? m[lcode] : 0;
    }
    case 11: return lcode <= 2 ? lcode : 0;  /* SEGV_MAPERR/ACCERR */
    case 10: return lcode <= 3 ? lcode : 0;  /* BUS_ADRALN/ADRERR/OBJERR */
    case 5: return lcode <= 2 ? lcode : lcode == 4 ? 1 : 0; /* TRAP_BRKPT/TRACE, HWBKPT */
    case 20: return lcode <= 6 ? lcode : 0;  /* CLD_* */
    default: return lcode;
    }
}

/* Linux ESR record in the sigframe (ESR_MAGIC), else 0. */
static void gs_find_records(const uint8_t *res, size_t len, const uint8_t **fpsimd, uint64_t *esr) {
    *fpsimd = 0;
    *esr = 0;
    for (size_t off = 0; off + 8 <= len;) {
        uint32_t magic = gs_rd32(res + off), size = gs_rd32(res + off + 4);
        if (!magic || size < 8 || size > len - off) break;
        if (magic == 0x46508001u && size >= 528) *fpsimd = res + off;
        if (magic == 0x45535201u && size >= 16) *esr = gs_rd64(res + off + 8);
        off += size;
    }
}

void lsk_sig_build_frame(int dsig, const uint8_t *lsi, const uint8_t *luc,
                         struct darwin_siginfo *si, struct darwin_ucontext64 *uc,
                         struct darwin_mcontext64 *mc) {
    gs_zero(si, sizeof(*si));
    gs_zero(uc, sizeof(*uc));
    gs_zero(mc, sizeof(*mc));
    int lcode = lsi ? (int32_t)gs_rd32(lsi + 8) : 0;
    si->signo = dsig;
    si->err = lsi ? (int32_t)gs_rd32(lsi + 4) : 0;
    si->code = lsk_sig_code_l2d(dsig, lcode);
    const uint8_t *sc = luc + LSK_LUC_MCONTEXT;
    int fault = lcode > 0 && lcode < 0x80 && (dsig == 4 || dsig == 5 || dsig == 8 || dsig == 10 || dsig == 11);
    if (lsi && fault) {
        si->addr = gs_rd64(lsi + 16);
    } else if (lsi && (lcode <= 0 || dsig == 20)) {
        si->pid = (int32_t)gs_rd32(lsi + 16);
        si->uid = gs_rd32(lsi + 20);
        if (dsig == 20) si->status = (int32_t)gs_rd32(lsi + 24);
        else if (lcode < 0 && lcode != -6) si->value = gs_rd64(lsi + 24);
    }

    uc->uc_onstack = (gs_rd32(luc + LSK_LUC_STACK + 8) & 1) ? 1 : 0;
    uc->uc_sigmask = gs_l2d_set(gs_rd64(luc + LSK_LUC_SIGMASK));
    uc->uc_stack.ss_sp = gs_rd64(luc + LSK_LUC_STACK);
    uc->uc_stack.ss_size = gs_rd64(luc + LSK_LUC_STACK + 16);
    uint32_t lflags = gs_rd32(luc + LSK_LUC_STACK + 8);
    uc->uc_stack.ss_flags = (int32_t)((lflags & 1) | ((lflags & 2) ? 4 : 0)); /* SS_ONSTACK, SS_DISABLE */
    uc->uc_mcsize = sizeof(*mc);
    uc->uc_mcontext = (uint64_t)(uintptr_t)mc;

    const uint8_t *fpsimd;
    uint64_t esr;
    gs_find_records(luc + LSK_LUC_RESERVED, 4096, &fpsimd, &esr);
    mc->es.far = gs_rd64(sc);
    mc->es.esr = (uint32_t)esr;
    for (unsigned i = 0; i < 29; i++) mc->ss.x[i] = gs_rd64(sc + 8 + 8 * i);
    mc->ss.fp = gs_rd64(sc + 8 + 8 * 29);
    mc->ss.lr = gs_strip(gs_rd64(sc + 8 + 8 * 30));
    mc->ss.sp = gs_rd64(sc + 256);
    mc->ss.pc = gs_strip(gs_rd64(sc + 264));
    mc->ss.cpsr = (uint32_t)gs_rd64(sc + 272);
    mc->ss.flags = 1; /* __DARWIN_ARM_THREAD_STATE64_FLAGS_NO_PTRAUTH: raw pc/lr/sp/fp */
    if (fpsimd) {
        mc->ns.fpsr = gs_rd32(fpsimd + 8);
        mc->ns.fpcr = gs_rd32(fpsimd + 12);
        uint8_t *v = (uint8_t *)mc->ns.v;
        for (unsigned i = 0; i < sizeof(mc->ns.v); i++) v[i] = fpsimd[16 + i];
    }
}

void lsk_sig_apply_frame(const struct darwin_ucontext64 *uc, const struct darwin_mcontext64 *mc,
                         uint32_t mask_given, uint8_t *luc, uint64_t never_block) {
    uint8_t *sc = luc + LSK_LUC_MCONTEXT;
    for (unsigned i = 0; i < 29; i++) gs_wr64(sc + 8 + 8 * i, mc->ss.x[i]);
    gs_wr64(sc + 8 + 8 * 29, mc->ss.fp);
    gs_wr64(sc + 8 + 8 * 30, gs_strip(mc->ss.lr));
    gs_wr64(sc + 256, mc->ss.sp);
    gs_wr64(sc + 264, gs_strip(mc->ss.pc));
    uint64_t pstate = gs_rd64(sc + 272);
    gs_wr64(sc + 272, (pstate & ~0xf0000000ULL) | (mc->ss.cpsr & 0xf0000000u)); /* NZCV only */
    const uint8_t *fp;
    uint64_t esr;
    gs_find_records(luc + LSK_LUC_RESERVED, 4096, &fp, &esr);
    if (fp) {
        uint8_t *w = (uint8_t *)fp;
        gs_wr32(w + 8, mc->ns.fpsr);
        gs_wr32(w + 12, mc->ns.fpcr);
        const uint8_t *v = (const uint8_t *)mc->ns.v;
        for (unsigned i = 0; i < sizeof(mc->ns.v); i++) w[16 + i] = v[i];
    }
    if (uc->uc_sigmask != mask_given) {
        uint64_t old = gs_rd64(luc + LSK_LUC_SIGMASK);
        uint64_t keep = old & ~gs_d2l_set(0xffffffffu); /* bits with no Darwin name */
        gs_wr64(luc + LSK_LUC_SIGMASK, (keep | gs_d2l_set(uc->uc_sigmask)) & ~never_block);
    }
}

/* Per-thread delivery state: the frame address of each active handler, to
 * tell a fault inside a guest handler from a later one after longjmp, and a
 * repeat counter for a handler that returns without fixing its fault. */
#define GS_THREADS 128
struct gs_thread {
    long tid;
    uint64_t active_sp[32];
    uint64_t last_pc, last_addr;
    uint32_t repeats;
    int has_default_altstack;
    uint64_t default_altstack_sp, default_altstack_size; /* lsk's, restored on SS_DISABLE */
};
static struct gs_thread g_gs[GS_THREADS];

static long gs_getpid(void) { return gs_sys(GS_NR_GETPID, 0, 0, 0, 0); }
static long gs_gettid(void) { return gs_sys(GS_NR_GETTID, 0, 0, 0, 0); }
static long gs_tgkill(long tid, int lsig) { return gs_sys(GS_NR_TGKILL, gs_getpid(), tid, lsig, 0); }

static struct gs_thread *gs_self(long tid) {
    for (int i = 0; i < GS_THREADS; i++)
        if (__atomic_load_n(&g_gs[i].tid, __ATOMIC_ACQUIRE) == tid) return &g_gs[i];
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < GS_THREADS; i++) {
            long cur = __atomic_load_n(&g_gs[i].tid, __ATOMIC_ACQUIRE);
            /* Second pass: reclaim the slot of an exited thread. */
            if (cur && (pass == 0 || gs_tgkill(cur, 0) != -3 /* ESRCH */)) continue;
            if (__atomic_compare_exchange_n(&g_gs[i].tid, &cur, tid, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
                gs_zero(g_gs[i].active_sp, sizeof(g_gs[i].active_sp));
                g_gs[i].last_pc = g_gs[i].last_addr = 0;
                g_gs[i].repeats = 0;
                g_gs[i].has_default_altstack = 0;
                return &g_gs[i];
            }
        }
    }
    return 0;
}

#define GS_REPEAT_LIMIT 64

typedef void (*gs_catcher)(int, void *, void *);

#ifdef GUEST_SIGNAL_HOST_TEST
static void gs_call(uintptr_t h, int dsig, struct darwin_siginfo *si, struct darwin_ucontext64 *uc) {
    ((gs_catcher)h)(dsig, si, uc);
}
#else
static void gs_call(uintptr_t h, int dsig, struct darwin_siginfo *si, struct darwin_ucontext64 *uc) {
    /* Darwin's _sigtramp calls the catcher with BLRAAZ. Guest pointers may
     * be IA-signed (arm64e libc) or raw (arm64 apps): strip, then sign for
     * this call. */
    void *raw = __builtin_ptrauth_strip((void *)h, 0);
    gs_catcher fn = (gs_catcher)__builtin_ptrauth_sign_unauthenticated(raw, 0, 0);
    fn(dsig, si, uc);
}
#endif

int lsk_guest_signal_dispatch(int lsig, void *info, void *luc_v, int synchronous) {
    if (!g_lsk_guest_signals || !luc_v) return 0;
    int dsig = lsk_sig_l2d(lsig);
    uintptr_t h = 0;
    uint32_t gmask = 0;
    int32_t gflags = 0;
    if (!dsig || !lsk_sig_guest_action(dsig, &h, &gmask, &gflags) || h == 0) return 0;
    if (h == 1) return !synchronous; /* SIG_IGN: drop async; a fault cannot be ignored */
    uint32_t *ks = lsk_kslot();
    if (ks && __atomic_load_n(&ks[0], __ATOMIC_RELAXED)) {
        /* Inside an lsk critical section: a guest handler could need the
         * lock held here. Re-raise at the outermost lsk_kexit(). */
        if (synchronous) return 0;
        __atomic_fetch_or(&ks[1], 1u << dsig, __ATOMIC_RELAXED);
        return 1;
    }
    long tid = gs_gettid();
    if (!ks || !lsk_thread_tid_is_guest(tid)) {
        /* lsk-internal threads never run guest code: hand a process-directed
         * signal to the main thread. */
        if (synchronous) return 0;
        long pid = gs_getpid();
        if (tid != pid && gs_tgkill(pid, lsig) == 0) return 1;
        return 0;
    }
    struct gs_thread *t = gs_self(tid);
    if (!t) return !synchronous;

    uint8_t *luc = (uint8_t *)luc_v;
    uint64_t isp = gs_rd64(luc + LSK_LUC_MCONTEXT + 256);
    uint64_t here = (uint64_t)(uintptr_t)__builtin_frame_address(0);
    if (synchronous && t->active_sp[dsig] && isp >= here && isp <= t->active_sp[dsig])
        return 0; /* the guest's own handler faulted: lsk reports it */

    struct darwin_siginfo si;
    struct darwin_ucontext64 uc;
    struct darwin_mcontext64 mc;
    lsk_sig_build_frame(dsig, (const uint8_t *)info, luc, &si, &uc, &mc);
    uint64_t fault_pc = mc.ss.pc;
    if (synchronous) {
        /* A handler that keeps returning to the same fault without changing
         * the context (and without removing itself) loops forever on Darwin
         * too; report it instead. Handlers that redirect pc never count. */
        if (fault_pc != t->last_pc || si.addr != t->last_addr) t->repeats = 0;
        if (t->repeats >= GS_REPEAT_LIMIT) {
            t->repeats = 0;
            return 0;
        }
    }
    if (gflags & D_SA_RESETHAND) {
        lsk_sig_guest_reset(dsig);
        lsk_guest_signal_sync_disposition(dsig, 0, 0, 0);
    }
    uint64_t block = gs_d2l_set(gmask);
    if (!(gflags & D_SA_NODEFER)) block |= 1ULL << (lsig - 1);
    block &= ~GS_NEVER_BLOCK;
    if (block) gs_sys(GS_NR_RT_SIGPROCMASK, 0 /* SIG_BLOCK */, (long)&block, 0, 8);
    if (synchronous) {
        /* lsk's crash handler runs with its signal blocked. A blocked fault
         * would make Linux reset the disposition and kill silently; keep it
         * deliverable so a fault in the guest handler still reaches lsk. */
        uint64_t self = 1ULL << (lsig - 1);
        gs_sys(GS_NR_RT_SIGPROCMASK, 1 /* SIG_UNBLOCK */, (long)&self, 0, 8);
    }
    uint32_t mask_given = uc.uc_sigmask;
    uint64_t saved_active = t->active_sp[dsig];
    t->active_sp[dsig] = here;
    gs_call(h, dsig, &si, &uc);
    t->active_sp[dsig] = saved_active;
    if (synchronous) {
        int same = mc.ss.pc == fault_pc;
        t->last_pc = same ? fault_pc : 0;
        t->last_addr = si.addr;
        t->repeats = same ? t->repeats + 1 : 0;
    }
    lsk_sig_apply_frame(&uc, &mc, mask_given, luc, GS_NEVER_BLOCK);
    return 1;
}

/* Linux handler for guest signals lsk does not own. */
struct gs_k_sigaction { void *handler; unsigned long flags; void *restorer; uint64_t mask; };

static void gs_default(int lsig) {
    /* The guest handler went away between delivery and dispatch: apply the
     * Linux default now and re-raise (terminating signals then terminate). */
    struct gs_k_sigaction dfl = { 0, 0, 0, 0 };
    gs_sys(GS_NR_RT_SIGACTION, lsig, (long)&dfl, 0, 8);
    uint64_t unblock = 1ULL << (lsig - 1);
    gs_sys(GS_NR_RT_SIGPROCMASK, 1 /* SIG_UNBLOCK */, (long)&unblock, 0, 8);
    gs_tgkill(gs_gettid(), lsig);
}

void lsk_guest_signal_entry(int lsig, void *info, void *uc) {
    if (lsk_guest_signal_dispatch(lsig, info, uc, 0)) return;
    uintptr_t h = 0;
    uint32_t m = 0;
    int32_t f = 0;
    int dsig = lsk_sig_l2d(lsig);
    if (dsig && lsk_sig_guest_action(dsig, &h, &m, &f) && h == 1) return;
    if (h <= 1) gs_default(lsig);
}

#ifndef GUEST_SIGNAL_HOST_TEST
extern void lsk_sigreturn(void); /* init.c, inside the seccomp allow range */
#else
static void lsk_sigreturn(void) {}
#endif

void lsk_guest_signal_sync_disposition(int dsig, uintptr_t handler, uint32_t mask, int32_t flags) {
    int lsig = lsk_sig_d2l(dsig);
    if (!g_lsk_guest_signals || !lsig || gs_lsk_owned(lsig) || lsig == 9 || lsig == 19) return;
    struct gs_k_sigaction act = { (void *)handler, 0, 0, 0 };
    if (handler > 1) {
        act.handler = (void *)gs_strip((uint64_t)(uintptr_t)lsk_guest_signal_entry);
        act.restorer = (void *)gs_strip((uint64_t)(uintptr_t)lsk_sigreturn);
        act.flags = L_SA_SIGINFO | L_SA_RESTORER;
        if (flags & D_SA_ONSTACK) act.flags |= L_SA_ONSTACK;
        if (flags & D_SA_RESTART) act.flags |= L_SA_RESTART;
        if (flags & D_SA_NODEFER) act.flags |= L_SA_NODEFER;
        act.mask = gs_d2l_set(mask) & ~GS_NEVER_BLOCK;
    }
    if (flags & D_SA_NOCLDSTOP) act.flags |= L_SA_NOCLDSTOP;
    if (flags & D_SA_NOCLDWAIT) act.flags |= L_SA_NOCLDWAIT;
    gs_sys(GS_NR_RT_SIGACTION, lsig, (long)&act, 0, 8);
}

void lsk_guest_signal_raise_pending(uint32_t darwin_bits) {
    long tid = gs_gettid();
    for (int d = 1; d < 32; d++)
        if ((darwin_bits & (1u << d)) && gs_d2l[d]) gs_tgkill(tid, gs_d2l[d]);
}

/* Darwin stack_t {ss_sp, ss_size, ss_flags} vs Linux {ss_sp, ss_flags,
 * ss_size}; SS_DISABLE is 4 on Darwin, 2 on Linux. */
struct gs_linux_stack { uint64_t sp; int32_t flags, pad; uint64_t size; };

long lsk_guest_sigaltstack(const void *dss, void *doss) {
    struct gs_linux_stack in, out;
    const struct darwin_sigstack *d = (const struct darwin_sigstack *)dss;
    struct gs_thread *t = gs_self(gs_gettid());
    long r = gs_sys(GS_NR_SIGALTSTACK, 0, (long)&out, 0, 0);
    if (r < 0) return r;
    /* The first guest change remembers lsk's own altstack (the crash
     * handler's stack-overflow reserve); SS_DISABLE restores it, and a query
     * reports it as no altstack, as a fresh Darwin thread has none. */
    if (t && !t->has_default_altstack) {
        t->has_default_altstack = 1;
        t->default_altstack_sp = (out.flags & 2) ? 0 : out.sp;
        t->default_altstack_size = (out.flags & 2) ? 0 : out.size;
    }
    if (d) {
        if (d->ss_flags & ~4) return -22; /* EINVAL: only SS_DISABLE may be set */
        if (out.flags & 1) return -1;     /* EPERM: running on it */
        in.pad = 0;
        if (d->ss_flags & 4) {
            in.sp = t ? t->default_altstack_sp : 0;
            in.size = t ? t->default_altstack_size : 0;
            in.flags = in.sp ? 0 : 2;
        } else {
            if (d->ss_size < 32768) return -12; /* Darwin MINSIGSTKSZ: ENOMEM */
            in.sp = d->ss_sp;
            in.size = d->ss_size;
            in.flags = 0;
        }
        r = gs_sys(GS_NR_SIGALTSTACK, (long)&in, 0, 0, 0);
        if (r < 0) return r;
    }
    if (doss) {
        struct darwin_sigstack *o = (struct darwin_sigstack *)doss;
        int lsk_own = t && t->default_altstack_sp && out.sp == t->default_altstack_sp;
        o->ss_sp = lsk_own ? 0 : out.sp;
        o->ss_size = lsk_own ? 0 : out.size;
        o->ss_flags = (out.flags & 1) | ((out.flags & 2) || lsk_own ? 4 : 0);
        o->pad = 0;
    }
    return 0;
}
