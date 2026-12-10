#pragma once
/* Darwin signal delivery to guest handlers (IOSWINE_GUEST_SIGNALS=1). */
#include <stdint.h>
#include <stddef.h>

/* Set once at __libkernel_init from IOSWINE_GUEST_SIGNALS; 0 keeps the
 * shadow-only sigaction of earlier builds. */
extern int g_lsk_guest_signals;
void lsk_guest_signals_init(int enabled);

/* Darwin <-> Linux (arm64) signal numbers; 0 = no counterpart. */
int lsk_sig_d2l(int dsig);
int lsk_sig_l2d(int lsig);

/* Darwin LP64 arm64 signal ABI (sys/_types/_siginfo.h, sys/_types/_ucontext.h,
 * mach/arm/_structs.h). */
struct darwin_siginfo {
    /* si_signo, si_errno, si_code, si_pid, si_uid, si_status, si_addr,
     * si_value, si_band (short names: libc headers define si_* macros) */
    int32_t signo, err, code, pid;
    uint32_t uid;
    int32_t status;
    uint64_t addr;
    uint64_t value;
    int64_t band;
    uint64_t pad[7];
};
struct darwin_sigstack {
    uint64_t ss_sp, ss_size;
    int32_t ss_flags, pad;
};
struct darwin_ucontext64 {
    int32_t uc_onstack;
    uint32_t uc_sigmask;
    struct darwin_sigstack uc_stack;
    uint64_t uc_link;
    uint64_t uc_mcsize;
    uint64_t uc_mcontext;
};
struct darwin_mcontext64 {
    struct { uint64_t far; uint32_t esr, exception; } es;
    struct { uint64_t x[29], fp, lr, sp, pc; uint32_t cpsr, flags; } ss;
    struct { uint64_t v[32][2]; uint32_t fpsr, fpcr; uint64_t pad; } ns;
};
_Static_assert(sizeof(struct darwin_siginfo) == 104, "Darwin LP64 siginfo_t");
_Static_assert(sizeof(struct darwin_ucontext64) == 56, "Darwin LP64 ucontext_t");
_Static_assert(sizeof(struct darwin_mcontext64) == 816, "Darwin arm64 __darwin_mcontext64");

/* Linux arm64 rt_sigframe layout used by the pure helpers below: ucontext
 * uc_stack at +16, uc_sigmask at +40, uc_mcontext (struct sigcontext) at
 * +176, its __reserved record chain at +464 (4096 bytes). */
#define LSK_LUC_STACK      16u
#define LSK_LUC_SIGMASK    40u
#define LSK_LUC_MCONTEXT   176u
#define LSK_LUC_RESERVED   464u
#define LSK_LUC_SIZE       (LSK_LUC_RESERVED + 4096u)

/* Darwin si_code from a Linux one for Darwin signal dsig. */
int lsk_sig_code_l2d(int dsig, int lcode);

/* Build the Darwin frame for Linux signal state: lsi is the 128-byte Linux
 * siginfo, luc an arm64 Linux ucontext. Pure (no syscalls). */
void lsk_sig_build_frame(int dsig, const uint8_t *lsi, const uint8_t *luc,
                         struct darwin_siginfo *si, struct darwin_ucontext64 *uc,
                         struct darwin_mcontext64 *mc);
/* Copy a handler's changes back into the Linux ucontext rt_sigreturn will
 * restore: registers, pc/sp/lr (PAC stripped), NZCV, NEON, and the mask
 * when uc_sigmask changed. never_block bits stay clear in the Linux mask. */
void lsk_sig_apply_frame(const struct darwin_ucontext64 *uc, const struct darwin_mcontext64 *mc,
                         uint32_t mask_given, uint8_t *luc, uint64_t never_block);

/* Called from a Linux handler (lsk crash handler for owned signals, the
 * guest entry for the others). Returns 1 when the signal was consumed (a
 * guest handler ran, or it was deferred/forwarded/ignored), 0 when the
 * caller should continue with its own handling (no guest handler, a
 * synchronous fault inside lsk, a fault inside the guest's own handler). */
int lsk_guest_signal_dispatch(int lsig, void *info, void *uc, int synchronous);

/* sigaction hook (bsd.c): a guest handler for a Linux signal lsk does not
 * own installs the guest entry, SIG_DFL/SIG_IGN restore Linux's. */
void lsk_guest_signal_sync_disposition(int dsig, uintptr_t handler, uint32_t mask, int32_t flags);

/* sigaltstack translation (Darwin stack_t <-> Linux). Returns 0 or -errno. */
long lsk_guest_sigaltstack(const void *dss, void *doss);

/* Deferred async signals (lsk_kexit): re-raise Darwin signals in bits. */
void lsk_guest_signal_raise_pending(uint32_t darwin_bits);

/* Host fixtures that compile bsd.c / thread.c / init.c without this file. */
#if defined(__linux__)
#pragma weak g_lsk_guest_signals
#pragma weak lsk_guest_signal_dispatch
#pragma weak lsk_guest_signal_sync_disposition
#pragma weak lsk_guest_sigaltstack
#pragma weak lsk_guest_signal_raise_pending
#define LSK_GUEST_SIGNALS_ON (&g_lsk_guest_signals != 0 && g_lsk_guest_signals)
#else
#define LSK_GUEST_SIGNALS_ON (g_lsk_guest_signals != 0)
#endif
