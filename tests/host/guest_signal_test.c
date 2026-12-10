/* guest_signal_test.c: Darwin signal delivery (libsystem_kernel/src/guest_signal.c).
 *
 * The build server is x86_64, so the Linux arm64 rt_sigframe is synthetic:
 * the frame builder, the write-back and the dispatcher run against an
 * arm64-shaped ucontext buffer exactly as the lsk crash handler hands it
 * over. The guest handler is host code. Masks, sigaltstack and the Linux
 * disposition use the real syscalls (same numbers and semantics for these
 * signals on x86_64).
 */
#define _GNU_SOURCE
#include <assert.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "guest_signal.c"

static int g_checks, g_failures;
#define CHECK(c) do { g_checks++; if (!(c)) { g_failures++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

/* ---- stubs for bsd.c / thread.c ---- */
static uintptr_t g_handler[32];
static uint32_t g_mask[32];
static int32_t g_flags[32];
static int g_resets, g_not_guest;
int lsk_sig_guest_action(int sig, uintptr_t *h, uint32_t *m, int32_t *f) {
    if (sig <= 0 || sig >= 32) return 0;
    *h = g_handler[sig]; *m = g_mask[sig]; *f = g_flags[sig];
    return 1;
}
void lsk_sig_guest_reset(int sig) { g_handler[sig] = 0; g_flags[sig] = 0; g_resets++; }
int lsk_thread_tid_is_guest(long tid) { (void)tid; return !g_not_guest; }

/* ---- synthetic Linux arm64 frame ---- */
static _Alignas(16) uint8_t g_luc[LSK_LUC_SIZE];
static uint8_t g_lsi[128];
static uint64_t rd64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }
static void wr64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }
static void wr32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }

static void make_frame(int lsig, int lcode, uint64_t addr, uint64_t sp) {
    memset(g_luc, 0, sizeof(g_luc));
    memset(g_lsi, 0, sizeof(g_lsi));
    wr32(g_lsi, (uint32_t)lsig);
    wr32(g_lsi + 8, (uint32_t)lcode);
    wr64(g_lsi + 16, addr);
    uint8_t *sc = g_luc + LSK_LUC_MCONTEXT;
    wr64(sc, addr);                                   /* fault_address */
    for (unsigned i = 0; i < 31; i++) wr64(sc + 8 + 8 * i, 0x1000 + i);
    wr64(sc + 256, sp);
    wr64(sc + 264, 0x1c0de000);                       /* pc */
    wr64(sc + 272, 0x60001000);                       /* pstate: Z C + bit 12 */
    wr64(g_luc + LSK_LUC_SIGMASK, (1ULL << 9) | (1ULL << 33)); /* Linux SIGUSR1 + an RT signal */
    wr64(g_luc + LSK_LUC_STACK, 0x7000);              /* uc_stack: on altstack */
    wr32(g_luc + LSK_LUC_STACK + 8, 1);
    wr64(g_luc + LSK_LUC_STACK + 16, 0x10000);
    uint8_t *res = g_luc + LSK_LUC_RESERVED;
    wr32(res, 0x46508001); wr32(res + 4, 528);        /* FPSIMD */
    wr32(res + 8, 0x08000010); wr32(res + 12, 0x03000000);
    for (unsigned i = 0; i < 512; i++) res[16 + i] = (uint8_t)i;
    wr32(res + 528, 0x45535201); wr32(res + 532, 16); /* ESR */
    wr64(res + 536, 0x92000046);
}

static void test_numbers_and_codes(void) {
    CHECK(lsk_sig_d2l(30) == 10 && lsk_sig_l2d(10) == 30); /* USR1 */
    CHECK(lsk_sig_d2l(10) == 7 && lsk_sig_l2d(7) == 10);   /* BUS */
    CHECK(lsk_sig_d2l(20) == 17 && lsk_sig_l2d(17) == 20); /* CHLD */
    CHECK(lsk_sig_d2l(7) == 0 && lsk_sig_d2l(29) == 0 && lsk_sig_l2d(30) == 0 && lsk_sig_l2d(16) == 0);
    for (int d = 1; d < 32; d++) if (lsk_sig_d2l(d)) CHECK(lsk_sig_l2d(lsk_sig_d2l(d)) == d);
    CHECK(lsk_sig_code_l2d(11, 1) == 1 && lsk_sig_code_l2d(11, 2) == 2 && lsk_sig_code_l2d(11, 9) == 0);
    CHECK(lsk_sig_code_l2d(8, 1) == 7 && lsk_sig_code_l2d(8, 3) == 1 && lsk_sig_code_l2d(8, 7) == 5);
    CHECK(lsk_sig_code_l2d(4, 1) == 1 && lsk_sig_code_l2d(4, 4) == 2 && lsk_sig_code_l2d(4, 2) == 4);
    CHECK(lsk_sig_code_l2d(30, 0) == 0x10001 && lsk_sig_code_l2d(6, -6) == 0x10001);
    CHECK(lsk_sig_code_l2d(30, -1) == 0x10002 && lsk_sig_code_l2d(14, -2) == 0x10003);
    CHECK(lsk_sig_code_l2d(11, 0x80) == 0);
}

static void test_build_and_apply(void) {
    struct darwin_siginfo si;
    struct darwin_ucontext64 uc;
    struct darwin_mcontext64 mc;
    make_frame(11, 2, 0xdead0, 0x5000);
    lsk_sig_build_frame(11, g_lsi, g_luc, &si, &uc, &mc);
    CHECK(si.signo == 11 && si.code == 2 && si.addr == 0xdead0 && si.pid == 0);
    CHECK(uc.uc_mcontext == (uintptr_t)&mc && uc.uc_mcsize == 816 && uc.uc_link == 0);
    CHECK(uc.uc_sigmask == (1u << 29)); /* Linux SIGUSR1 -> Darwin 30; the RT bit has no name */
    CHECK(uc.uc_onstack == 1 && uc.uc_stack.ss_sp == 0x7000 && uc.uc_stack.ss_size == 0x10000 &&
          uc.uc_stack.ss_flags == 1);
    CHECK(mc.es.far == 0xdead0 && mc.es.esr == 0x92000046 && mc.es.exception == 0);
    CHECK(mc.ss.x[0] == 0x1000 && mc.ss.x[28] == 0x1000 + 28 && mc.ss.fp == 0x1000 + 29 && mc.ss.lr == 0x1000 + 30);
    CHECK(mc.ss.sp == 0x5000 && mc.ss.pc == 0x1c0de000 && mc.ss.cpsr == 0x60001000 && mc.ss.flags == 1);
    CHECK(mc.ns.fpsr == 0x08000010 && mc.ns.fpcr == 0x03000000 && ((uint8_t *)mc.ns.v)[511] == 255);

    /* kill(2) style: pid/uid, no address. */
    make_frame(10, 0, 0, 0x5000);
    wr32(g_lsi + 16, 4242); wr32(g_lsi + 20, 2000);
    lsk_sig_build_frame(30, g_lsi, g_luc, &si, &uc, &mc);
    CHECK(si.signo == 30 && si.code == 0x10001 && si.pid == 4242 && si.uid == 2000 && !si.addr);

    /* The handler's changes come back; untouched mask leaves Linux's as is. */
    make_frame(11, 1, 0x10, 0x5000);
    lsk_sig_build_frame(11, g_lsi, g_luc, &si, &uc, &mc);
    uint32_t given = uc.uc_sigmask;
    mc.ss.pc += 4; mc.ss.x[0] = 42; mc.ss.sp -= 16; mc.ss.cpsr = 0x80000000 | 0x3c0;
    mc.ns.v[3][1] = 0x1122334455667788ULL; mc.ns.fpsr = 0x1f;
    lsk_sig_apply_frame(&uc, &mc, given, g_luc, 0);
    uint8_t *sc = g_luc + LSK_LUC_MCONTEXT;
    CHECK(rd64(sc + 264) == 0x1c0de004 && rd64(sc + 8) == 42 && rd64(sc + 256) == 0x5000 - 16);
    CHECK(rd64(sc + 272) == (0x80000000ULL | 0x1000)); /* NZCV taken, the rest of pstate kept */
    CHECK(rd64(g_luc + LSK_LUC_RESERVED + 16 + 3 * 16 + 8) == 0x1122334455667788ULL);
    CHECK((uint32_t)rd64(g_luc + LSK_LUC_RESERVED + 8) == 0x1f);
    CHECK(rd64(g_luc + LSK_LUC_SIGMASK) == ((1ULL << 9) | (1ULL << 33)));
    /* A changed uc_sigmask: Darwin bits mapped, unnamed Linux bits kept,
     * never-block bits dropped. */
    uc.uc_sigmask = (1u << 13) | (1u << 10); /* Darwin SIGALRM(14), SIGSEGV(11) */
    lsk_sig_apply_frame(&uc, &mc, given, g_luc, 1ULL << 10);
    CHECK(rd64(g_luc + LSK_LUC_SIGMASK) == ((1ULL << 13) | (1ULL << 33)));
}

/* ---- dispatcher ---- */
static int g_calls;
static int g_nested_result = -1;
static uint64_t g_mask_seen;
static void catcher_fix(int sig, void *info, void *ucv) {
    struct darwin_siginfo *si = info;
    struct darwin_ucontext64 *uc = ucv;
    struct darwin_mcontext64 *mc = (struct darwin_mcontext64 *)(uintptr_t)uc->uc_mcontext;
    g_calls++;
    assert(sig == si->signo);
    syscall(SYS_rt_sigprocmask, SIG_BLOCK, NULL, &g_mask_seen, 8);
    mc->ss.pc += 4;
    mc->ss.x[0] = (uint64_t)si->addr;
}
static void catcher_same(int sig, void *info, void *ucv) { (void)sig; (void)info; (void)ucv; g_calls++; }
static void catcher_nested(int sig, void *info, void *ucv) {
    (void)info; (void)ucv;
    g_calls++;
    /* A fault inside the guest handler: lsk reports it instead. */
    static _Alignas(16) uint8_t saved[LSK_LUC_SIZE];
    memcpy(saved, g_luc, sizeof(saved));
    /* The frame address, not a local: ASan may keep locals on a fake stack. */
    make_frame(lsk_sig_d2l(sig), 1, 0x20, (uint64_t)(uintptr_t)__builtin_frame_address(0));
    g_nested_result = lsk_guest_signal_dispatch(lsk_sig_d2l(sig), g_lsi, g_luc, 1);
    memcpy(g_luc, saved, sizeof(saved));
}

static void test_dispatch(void) {
    uint64_t none = 0, old;
    syscall(SYS_rt_sigprocmask, SIG_SETMASK, &none, &old, 8);
    g_lsk_guest_signals = 0;
    g_handler[11] = (uintptr_t)catcher_fix;
    make_frame(11, 1, 0xbad0, 0x5000);
    CHECK(lsk_guest_signal_dispatch(11, g_lsi, g_luc, 1) == 0 && g_calls == 0); /* flag off */
    g_lsk_guest_signals = 1;

    /* SIGSEGV with a guest handler: it sees the Darwin frame, its pc fix
     * and register change reach the Linux context. Guest sa_mask (Darwin
     * SIGUSR1) is blocked during the handler, the fault itself is not. */
    g_mask[11] = 1u << 29;
    uint64_t segv_blocked = 1ULL << 10; /* as the kernel leaves it in lsk's crash handler */
    syscall(SYS_rt_sigprocmask, SIG_SETMASK, &segv_blocked, NULL, 8);
    uint64_t pc0 = rd64(g_luc + LSK_LUC_MCONTEXT + 264);
    CHECK(lsk_guest_signal_dispatch(11, g_lsi, g_luc, 1) == 1 && g_calls == 1);
    CHECK(rd64(g_luc + LSK_LUC_MCONTEXT + 264) == pc0 + 4 && rd64(g_luc + LSK_LUC_MCONTEXT + 8) == 0xbad0);
    CHECK((g_mask_seen & (1ULL << 9)) && !(g_mask_seen & (1ULL << 10)));
    syscall(SYS_rt_sigprocmask, SIG_SETMASK, &none, NULL, 8);

    /* SIG_DFL: the caller's default (lsk report). SIG_IGN: drop async only. */
    g_handler[11] = 0;
    CHECK(lsk_guest_signal_dispatch(11, g_lsi, g_luc, 1) == 0);
    g_handler[30] = 1;
    make_frame(10, 0, 0, 0x5000);
    CHECK(lsk_guest_signal_dispatch(10, g_lsi, g_luc, 0) == 1);
    g_handler[11] = 1;
    CHECK(lsk_guest_signal_dispatch(11, g_lsi, g_luc, 1) == 0);

    /* Inside an lsk critical section: async deferred to lsk_kexit, a fault
     * goes to lsk. */
    g_handler[30] = (uintptr_t)catcher_same;
    g_handler[11] = (uintptr_t)catcher_same;
    lsk_host_kslot[0] = 1;
    int before = g_calls;
    CHECK(lsk_guest_signal_dispatch(10, g_lsi, g_luc, 0) == 1 && g_calls == before);
    CHECK(lsk_host_kslot[1] == (1u << 30));
    CHECK(lsk_guest_signal_dispatch(11, g_lsi, g_luc, 1) == 0);
    lsk_host_kslot[0] = 0;
    lsk_host_kslot[1] = 0;

    /* A thread that runs no guest code never runs a guest handler. */
    g_not_guest = 1;
    CHECK(lsk_guest_signal_dispatch(11, g_lsi, g_luc, 1) == 0 && g_calls == before);
    g_not_guest = 0;

    /* Fault inside the handler for the same signal: lsk's. */
    g_handler[11] = (uintptr_t)catcher_nested;
    make_frame(11, 1, 0x10, 0x5000);
    CHECK(lsk_guest_signal_dispatch(11, g_lsi, g_luc, 1) == 1 && g_nested_result == 0);
    syscall(SYS_rt_sigprocmask, SIG_SETMASK, &none, NULL, 8);

    /* A handler returning to the same fault unchanged: delivered up to the
     * limit, then lsk reports. One that moves pc is never limited. */
    g_handler[11] = (uintptr_t)catcher_same;
    int delivered = 0;
    for (int i = 0; i < GS_REPEAT_LIMIT + 5; i++) {
        make_frame(11, 1, 0x30, 0x5000);
        if (!lsk_guest_signal_dispatch(11, g_lsi, g_luc, 1)) break;
        delivered++;
    }
    CHECK(delivered == GS_REPEAT_LIMIT);
    g_handler[11] = (uintptr_t)catcher_fix;
    delivered = 0;
    for (int i = 0; i < 2 * GS_REPEAT_LIMIT; i++) {
        make_frame(11, 1, 0x30, 0x5000);
        delivered += lsk_guest_signal_dispatch(11, g_lsi, g_luc, 1);
    }
    CHECK(delivered == 2 * GS_REPEAT_LIMIT);
    syscall(SYS_rt_sigprocmask, SIG_SETMASK, &none, NULL, 8);

    /* SA_RESETHAND: the shadow goes back to SIG_DFL on delivery. */
    g_flags[11] = 0x4;
    int resets = g_resets;
    make_frame(11, 1, 0x40, 0x5000);
    CHECK(lsk_guest_signal_dispatch(11, g_lsi, g_luc, 1) == 1 && g_resets == resets + 1 && g_handler[11] == 0);
    syscall(SYS_rt_sigprocmask, SIG_SETMASK, &old, NULL, 8);
}

static void test_disposition(void) {
    struct gs_k_sigaction cur;
    g_lsk_guest_signals = 1;
    /* Darwin SIGUSR1 (30) -> Linux 10 with SA_ONSTACK|SA_RESTART and the
     * Darwin mask (SIGALRM 14) translated; never-block bits dropped. */
    lsk_guest_signal_sync_disposition(30, 0x1234, (1u << 13) | (1u << 10), 0x1 | 0x2);
    syscall(SYS_rt_sigaction, 10, NULL, &cur, 8);
    CHECK(cur.handler == (void *)lsk_guest_signal_entry);
    CHECK((cur.flags & (L_SA_SIGINFO | L_SA_ONSTACK | L_SA_RESTART)) == (L_SA_SIGINFO | L_SA_ONSTACK | L_SA_RESTART));
    CHECK((cur.mask & (1ULL << 13)) && !(cur.mask & (1ULL << 10)));
    lsk_guest_signal_sync_disposition(30, 1, 0, 0);
    syscall(SYS_rt_sigaction, 10, NULL, &cur, 8);
    CHECK(cur.handler == (void *)1);
    lsk_guest_signal_sync_disposition(30, 0, 0, 0);
    syscall(SYS_rt_sigaction, 10, NULL, &cur, 8);
    CHECK(cur.handler == (void *)0);
    /* lsk-owned signals keep lsk's handler. */
    struct gs_k_sigaction before, after;
    syscall(SYS_rt_sigaction, 11, NULL, &before, 8);
    lsk_guest_signal_sync_disposition(11, 0x1234, 0, 0);
    syscall(SYS_rt_sigaction, 11, NULL, &after, 8);
    CHECK(before.handler == after.handler);
}

static void test_sigaltstack(void) {
    static uint8_t lsk_stack[65536], guest_stack[65536];
    stack_t lsk = { .ss_sp = lsk_stack, .ss_size = sizeof(lsk_stack), .ss_flags = 0 }, now;
    assert(sigaltstack(&lsk, NULL) == 0);
    struct darwin_sigstack d = {0}, o;
    /* lsk's own altstack reads as none, as on a fresh Darwin thread. */
    CHECK(lsk_guest_sigaltstack(NULL, &o) == 0 && o.ss_flags == 4 && o.ss_sp == 0);
    d.ss_sp = (uintptr_t)guest_stack; d.ss_size = sizeof(guest_stack);
    CHECK(lsk_guest_sigaltstack(&d, &o) == 0);
    CHECK(sigaltstack(NULL, &now) == 0 && now.ss_sp == guest_stack && now.ss_size == sizeof(guest_stack));
    CHECK(lsk_guest_sigaltstack(NULL, &o) == 0 && o.ss_sp == (uintptr_t)guest_stack && o.ss_flags == 0);
    d.ss_size = 4096;
    CHECK(lsk_guest_sigaltstack(&d, NULL) == -12);
    d.ss_flags = 1;
    CHECK(lsk_guest_sigaltstack(&d, NULL) == -22);
    /* SS_DISABLE restores lsk's, not nothing. */
    d.ss_flags = 4;
    CHECK(lsk_guest_sigaltstack(&d, NULL) == 0);
    CHECK(sigaltstack(NULL, &now) == 0 && now.ss_sp == lsk_stack && !(now.ss_flags & SS_DISABLE));
    stack_t off = { .ss_flags = SS_DISABLE };
    sigaltstack(&off, NULL);
}

int main(void) {
    test_numbers_and_codes();
    test_build_and_apply();
    test_dispatch();
    test_disposition();
    test_sigaltstack();
    printf("guest_signal_test: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
