#include "linux.h"
#include "bsd_io.h"
#include "libkernel_funcs.h"
#include "lsd.h"
#include "rn_trace.h"
#include "snapshot.h"
#include "thread_suspend.h"
#include "thread_debug.h"
#include "gap_log.h"
#include "crash_report.h"
#include "hangwd.h"
#include "guest_signal.h"
#include <stdint.h>
#include <stddef.h>

extern const struct iosw_dyld_all_image_infos *ioswine_task_dyld_infos;

extern void *iosw_ref____kernelVersionString;
extern void *iosw_ref____kernelVersionNumber;
extern void *iosw_ref__mach_errors;
extern uint32_t *iosw_ref_port_obj_table_size;
extern void *iosw_ref_important_boost_assertion_token;
extern void *iosw_ref_normal_boost_assertion_token;
extern void *iosw_ref_non_boost_assertion_token;
extern void *iosw_ref_denap_boost_assertion_token;
extern void *iosw_ref_NDR_record;
extern void *iosw_ref_update_tpidr;
extern void *iosw_ref_vprintf_stderr_func;
extern void *iosw_ref_mach_error_full_diag;
extern void *iosw_ref_port_obj_table;
extern uint32_t *iosw_ref__cpu_capabilities;
extern uint32_t *iosw_ref__cpu_has_altivec;
extern void *iosw_ref___syscall_logger;
extern int32_t *iosw_ref__current_pid;
extern uint64_t *iosw_ref_vm_page_size;
extern uint32_t *iosw_ref_vm_page_shift;
extern uint64_t *iosw_ref_vm_page_mask;
extern uint64_t *iosw_ref_vm_kernel_page_size;
extern uint64_t *iosw_ref_vm_kernel_page_mask;
extern uint32_t *iosw_ref_mach_task_self_;
extern uint32_t *iosw_ref_vm_kernel_page_shift;
extern uint32_t *iosw_ref_bootstrap_port;
extern void *iosw_ref__os_alloc_once_table;
extern int32_t *iosw_ref_errno;
extern void *iosw_ref_internal_catch_exc_subsystem;

/* Main thread TSD buffer.
 * In Darwin arm64, struct _pthread is at (tpidr_el0 - 224).
 * By placing tpidr_el0 at offset 0x1000 within a 16 KiB buffer,
 * (tpidr_el0 - 224) and all TSD slots [0..256] are safely resident.
 */
static uint64_t g_main_thread_buf[16384 / sizeof(uint64_t)] __attribute__((aligned(16384)));
static int g_main_errno = 0;
const struct libkernel_funcs *g_kernel_funcs;

/* Signal handler for debugging early crashes */
__asm__(
".text\n"
".globl _lsk_sigreturn\n"
"_lsk_sigreturn:\n"
"    mov x8, #139\n"
"    svc #0\n"
"    brk #0\n"
);
void lsk_sigreturn(void);

struct k_sigaction {
    void (*handler)(int, void *, void *);
    unsigned long flags;
    void (*restorer)(void);
    uint64_t mask;
};

static inline void *raw_code_ptr(uint64_t v) {
    /* Strip PAC bits so Linux rt_sigaction receives a canonical handler/restorer. */
    __asm__ volatile("xpaci %0" : "+r"(v));
    return (void *)v;
}

static struct lsk_crash_gate g_crash_gate = { 0, 0, 0 };

static void crash_first_epilogue(void *arg) {
    uint64_t pc = (uint64_t)(uintptr_t)arg;
    if (pc == 0x1be046260ULL || (pc >= 0x1be000000ULL && pc < 0x1be100000ULL)) {
        extern void workq_dump_state(void);
        workq_dump_state();
    }
    iosw_gap_exit_flush();
}

static void crash_handler(int sig, void *info, void *uc) {
    struct lsk_sigcontext_a64 *mc = NULL;
    if (uc && lsk_addr_readable((uint64_t)(uintptr_t)uc + 176, sizeof(*mc))) {
        mc = (struct lsk_sigcontext_a64 *)((uint8_t *)uc + 176);
    }
    if ((sig == 11 /* SIGSEGV */ || sig == 7 /* SIGBUS */) && mc) {
        uintptr_t pc = (uintptr_t)raw_code_ptr(mc->pc);
        if (lsk_uaccess_fixup(pc, &mc->pc)) return;
    }
    /* IOSWINE_GUEST_SIGNALS=1: the guest's handler first (crash reporters,
     * runtimes that resume from faults); lsk reports what it leaves. */
    if (lsk_guest_signal_dispatch(sig, info, uc, 1)) return;
    uint64_t fault_addr = 0;
    if (info && lsk_addr_readable((uint64_t)(uintptr_t)info + 16, 8)) {
        fault_addr = *(const uint64_t *)((const uint8_t *)info + 16);
    }
    uint64_t crash_tid = (uint64_t)sys0(SYS_gettid);
    uint64_t pc_stripped = mc ? lsk_strip_pac(mc->pc) : 0;

    struct lsk_crash_ctx ctx = {
        .sig = sig,
        .tid = crash_tid,
        .fault_addr = fault_addr,
        .mc = mc,
        .dyld_infos = __atomic_load_n(&ioswine_task_dyld_infos, __ATOMIC_ACQUIRE),
        .lsk_base = 0x300000000ULL,
        .include_apple_probes = 1,
        .on_first_after_write = crash_first_epilogue,
        .on_first_arg = (void *)(uintptr_t)pc_stripped,
    };
    lsk_crash_report_emit(&g_crash_gate, 2, &ctx, NULL);
    sys1(SYS_exit_group, 128 + sig);
}

/* Diagnostics: SIGQUIT dumps every thread's pc/lr and frame chain without exiting (send it from outside,
 * e.g. the devq "*-dump" tests). The receiving thread re-signals all other threads with SIGUSR2. */
struct init_buf {
    char data[256];
    size_t len;
};
static void ib_init(struct init_buf *b) { b->len = 0; }
static void ib_str(struct init_buf *b, const char *s) {
    while (*s && b->len < sizeof(b->data) - 1) b->data[b->len++] = *s++;
}
static void ib_hex0x(struct init_buf *b, uint64_t val) {
    static const char hex[] = "0123456789abcdef";
    ib_str(b, "0x");
    for (int i = 15; i >= 0 && b->len < sizeof(b->data) - 1; i--) {
        b->data[b->len++] = hex[(val >> (i * 4)) & 0xf];
    }
}
static void ib_flush(struct init_buf *b) {
    if (b->len > 0) {
        sys_write(2, b->data, b->len);
        b->len = 0;
    }
}

static volatile int g_dump_lock;
static void dump_frames(const char *tag, void *uc) {
    (void)tag;
    uint64_t t = 0;
    __asm__ volatile("mrs %0, tpidr_el0" : "=r"(t));
    uint32_t tsd3 = 0xdead;
    if (lsk_addr_readable(t + 24, 4)) {
        tsd3 = *(volatile uint32_t *)(t + 24);
    }

    const struct lsk_sigcontext_a64 *mc = NULL;
    if (uc && lsk_addr_readable((uint64_t)(uintptr_t)uc + 176, sizeof(*mc))) {
        mc = (const struct lsk_sigcontext_a64 *)((const uint8_t *)uc + 176);
    }
    lsk_dump_frames_emit(&g_dump_lock, 2, (uint64_t)sys0(SYS_gettid), tsd3, mc,
                         __atomic_load_n(&ioswine_task_dyld_infos, __ATOMIC_ACQUIRE),
                         0x300000000ULL);
}

static void usr2_handler(int sig, void *info, void *uc) {
    (void)sig;
    (void)info;
    dump_frames("", uc);
}

static void quit_handler(int sig, void *info, void *uc) {
    (void)sig;
    (void)info;
    /* Task 016/048: dump the live-thread registry first so it prints even if
     * later frame walking or optional state probes encounter anything odd. */
    {
        extern void lsk_thread_dump(void);
        lsk_thread_dump();
    }
    {
        struct init_buf b;
        for (int i = 0; i < 64; i++) {
            struct ulock_dbg dbg;
            if (!lsk_ulock_dbg_read(i, &dbg)) continue;
            ib_init(&b);
            ib_str(&b, "[lsk ULOCK] tid="); ib_hex0x(&b, (uint64_t)dbg.tid);
            ib_str(&b, " op="); ib_hex0x(&b, dbg.op);
            ib_str(&b, " addr="); ib_hex0x(&b, dbg.addr);
            ib_str(&b, " val="); ib_hex0x(&b, dbg.val);
            /* The waiter can resume and unmap addr immediately after the
             * snapshot. Never dereference that guest pointer in SIGQUIT. */
            ib_str(&b, "\n");
            ib_flush(&b);
        }
    }
    {
        /* Queue and target chain of each sleeping dispatch_sync waiter, then
         * the workqueue's request accounting (lost-wakeup triage). */
        extern void lsk_dispatch_dump_waiters(void);
        extern void workq_dump_summary(void);
        lsk_dispatch_dump_waiters();
        workq_dump_summary();
    }
    if (lsk_addr_readable(0x1eccb3e78ULL, 4)) {
        struct init_buf b;
        ib_init(&b);
        ib_str(&b, "[lsk DUMP] CF lock 0x1eccb3e78 = ");
        ib_hex0x(&b, *(volatile uint32_t *)0x1eccb3e78ULL);
        ib_str(&b, "\n");
        ib_flush(&b);
    }
    dump_frames("", uc);
    long self = sys0(SYS_gettid);
    long pid = sys0(SYS_getpid);
    int fd = (int)sys4(SYS_openat, -100, (long)"/proc/self/task", 0x4000 /* O_DIRECTORY (arm64) */, 0);
    if (fd < 0) return;
    char buf[2048];
    for (;;) {
        long n = sys3(SYS_getdents64, fd, (long)buf, sizeof(buf));
        if (n <= 0) break;
        for (long off = 0; off < n;) {
            uint16_t reclen = *(uint16_t *)(buf + off + 16);
            const char *name = buf + off + 19;
            long tid = 0;
            for (int i = 0; name[i] >= '0' && name[i] <= '9'; i++) tid = tid * 10 + (name[i] - '0');
            if (tid > 0 && tid != self) sys3(131 /* tgkill */, pid, tid, 12 /* SIGUSR2 */);
            off += reclen;
        }
    }
    sys1(SYS_close, fd);
}

static void ensure_quit_signal(void) {
    struct k_sigaction sa;
    void (*qfn)(int, void *, void *) = (void (*)(int, void *, void *))raw_code_ptr((uint64_t)quit_handler);
    void (*ufn)(int, void *, void *) = (void (*)(int, void *, void *))raw_code_ptr((uint64_t)usr2_handler);
    void (*rfn)(void) = (void (*)(void))raw_code_ptr((uint64_t)lsk_sigreturn);

    sa.flags = 0x00000004 | 0x04000000 | 0x10000000; /* SA_SIGINFO | SA_RESTORER | SA_RESTART */
    sa.restorer = rfn;
    sa.mask = 0;

    struct k_sigaction cur;
    cur.handler = 0;
    long qret = sys4(SYS_rt_sigaction, 3, 0, &cur, 8);
    if (qret != 0 || cur.handler != qfn) {
        sa.handler = qfn;
        long r = sys4(SYS_rt_sigaction, 3, &sa, 0, 8);
        if (r < 0) sys_write(2, "[lsk] warning: rt_sigaction(SIGQUIT) failed\n", 44);
    }

    cur.handler = 0;
    long uret = sys4(SYS_rt_sigaction, 12, 0, &cur, 8);
    if (uret != 0 || cur.handler != ufn) {
        sa.handler = ufn;
        long r = sys4(SYS_rt_sigaction, 12, &sa, 0, 8);
        if (r < 0) sys_write(2, "[lsk] warning: rt_sigaction(SIGUSR2) failed\n", 44);
    }

    uint64_t unblock = (1ULL << (3 - 1)) | (1ULL << (12 - 1)) |
                       (1ULL << (4 - 1)) | (1ULL << (5 - 1)) |
                       (1ULL << (7 - 1)) | (1ULL << (11 - 1));
    long mret = sys4(SYS_rt_sigprocmask, 1 /* SIG_UNBLOCK */, (long)&unblock, 0, 8);
    if (mret < 0) sys_write(2, "[lsk] warning: rt_sigprocmask unblock failed\n", 45);
}

static uint8_t g_main_altstack[65536] __attribute__((aligned(16)));

static void install_crash_handlers(void) {
    struct { void *ss_sp; int ss_flags; size_t ss_size; } ss = {
        g_main_altstack, 0, sizeof(g_main_altstack)
    };
    sys2(132 /* SYS_sigaltstack */, (long)&ss, 0);
    struct k_sigaction sa;
    sa.handler = (void (*)(int, void *, void *))raw_code_ptr((uint64_t)crash_handler);
    sa.flags = 0x00000004 | 0x04000000 | 0x08000000; /* SA_SIGINFO | SA_RESTORER | SA_ONSTACK */
    sa.restorer = (void (*)(void))raw_code_ptr((uint64_t)lsk_sigreturn);
    sa.mask = 0;

    sys4(SYS_rt_sigaction, 4, &sa, 0, 8);  /* SIGILL */
    sys4(SYS_rt_sigaction, 5, &sa, 0, 8);  /* SIGTRAP */
    sys4(SYS_rt_sigaction, 6, &sa, 0, 8);  /* SIGABRT: abort() via __pthread_kill */
    long bus_r = sys4(SYS_rt_sigaction, 7, &sa, 0, 8);  /* SIGBUS */
    long segv_r = sys4(SYS_rt_sigaction, 11, &sa, 0, 8); /* SIGSEGV */
    ensure_quit_signal();
    if (bus_r == 0 && segv_r == 0) lsk_uaccess_enable();
}

static uint64_t dummy_tpro_stub(void) {
    return 0;
}

#include "lsk_env.h"

static char s_munge_token[] = "PTHREAD_PTR_MUNGE_TOKEN=0x12345678";
static struct lsk_env g_lsk_env;

const char *lsk_getenv(const char *name) {
    return lsk_env_get(&g_lsk_env, name);
}

/* Mach-O: ___libkernel_init */
void __libkernel_init(const void *funcs, const char *envp[], const char *apple[], const void *vars) {
    int trace = lsk_env_init(&g_lsk_env, envp, s_munge_token);
    extern void lsk_errno_log_init(void);
    lsk_errno_log_init();
    /* Version banner (067): printed unconditionally as the very first
     * log line, before any gated logging, so a device log proves which
     * binary ran even when IOSWINE_LOG=1 was not set. Lane 08
     * acceptance doc section 0 step 1 requires it. */
    sys_write(2, "[lsk] ioswine-067 2026-11-18\n", 29);
    int lsk_log = (lsk_getenv("IOSWINE_LOG") != NULL);
    extern void lsk_net_trace_init(void);
    lsk_net_trace_init();
    if (lsk_log) sys_write(2, "[lsk] __libkernel_init entered\n", 31);
    {
        const char *gs = lsk_getenv("IOSWINE_GUEST_SIGNALS");
        lsk_guest_signals_init(gs && gs[0] == '1' && !gs[1]);
    }
    install_crash_handlers();
    (void)vars;

    /* The six 23G90 functionVariantInfo entries select per-process MTE
     * predicates in QuartzCore, AVConference and libdispatch. Their default
     * variants all return zero. The __TPRO_CONST slots have no slide-v5
     * entries; each caller uses BRAA target, &slot (IA/address/zero). */
    typedef uint64_t (*__ptrauth(0, 1, 0) tpro_slot)(void);
    tpro_slot *slots = (tpro_slot *)0x1ec954000ull;
    if (sys_mprotect((void *)slots, 16384, 3 /* PROT_READ|PROT_WRITE */) == 0) {
        for (int i = 0; i < 6; i++) slots[i] = dummy_tpro_stub;
        sys_mprotect((void *)slots, 16384, 1 /* PROT_READ */);
        if (lsk_log) sys_write(2, "[lsk] __TPRO_CONST stubs initialized\n", 37);
    } else {
        if (lsk_log) sys_write(2, "[lsk] warning: mprotect __TPRO_CONST failed\n", 44);
    }

    if (trace) {
        extern void ipc_set_trace(int trace);
        ipc_set_trace(1);
    }

    g_kernel_funcs = funcs;

    /* Set up main thread TSD base in tpidr_el0 */
    uint64_t *tsd = &g_main_thread_buf[0x1000 / sizeof(uint64_t)];
    lsk_thread_init_main_tsd(tsd, &g_main_errno);
    __asm__ volatile("msr tpidr_el0, %0" :: "r"(tsd) : "memory");

    struct k_sigaction park = {
        .handler = raw_code_ptr((uint64_t)lsk_thread_park_handler),
        .restorer = raw_code_ptr((uint64_t)lsk_sigreturn),
        .flags = 0x00000004 | 0x04000000 | 0x10000000, /* SIGINFO | RESTORER | RESTART */
    };
    uint64_t park_mask = LSK_THREAD_PARK_MASK;
    if (sys4(SYS_rt_sigaction, LSK_THREAD_PARK_SIGNAL, &park, 0, 8) == 0 &&
        sys4(SYS_rt_sigprocmask, 1 /* SIG_UNBLOCK */, &park_mask, 0, 8) == 0)
        lsk_thread_park_init();

    extern void ipc_init(void);
    ipc_init();

    /* System daemons (Muse task 009): cfprefsd, notifyd, MobileGestalt, lsd, container, csops.
     * IOSWINE_NO_DAEMONS=1 disables them (A/B debugging). daemons_init() also runs svchost_init(). */
    if (!lsk_getenv("IOSWINE_NO_DAEMONS")) {
        extern int daemons_init(void);
        lsd_load_main_bundle(apple);
        daemons_init();
    } else {
        const char *svc_ping = lsk_getenv("IOSWINE_SVC_PING");
        if (svc_ping && svc_ping[0] == '1' && svc_ping[1] == '\0') {
            extern int svchost_init(void);
            svchost_init();
        }
    }

    /* Fake FrontBoard + RunningBoard (Muse task 004), opt-in until verified on device. */
    const char *fb = lsk_getenv("IOSWINE_FAKEBOARD");
    if (fb && fb[0] == '1') {
        extern int fakeboard_init(void);
        extern int fakerb_init(void);
        extern void fakerb_set_self_pid(uint32_t pid);
        fakeboard_init();
        fakerb_init();
        fakerb_set_self_pid((uint32_t)sys0(SYS_getpid));
        /* Fake BackBoardServices HID event delivery manager (task 019,
         * folded in from 018): serves com.apple.backboard.hid-services.xpc
         * over svchost so +[BKSHIDEventDeliveryManager sharedInstance] can
         * stay live and _UIEventDeferringManager can save records.
         * Same init path as fakeboard; IOSWINE_BKSHID=0 opts it out
         * (bkshid_is_enabled), the A/B control for the device run. */
        extern int bkshid_init(void);
        bkshid_init();
    }

    /* Initialize Apple data exports */
    if (iosw_ref_mach_task_self_) *iosw_ref_mach_task_self_ = 0x103;
    if (iosw_ref_bootstrap_port) *iosw_ref_bootstrap_port = 0x203;
    if (iosw_ref_vm_page_size) *iosw_ref_vm_page_size = 16384;
    if (iosw_ref_vm_page_shift) *iosw_ref_vm_page_shift = 14;
    if (iosw_ref_vm_page_mask) *iosw_ref_vm_page_mask = 0x3fff;
    if (iosw_ref_vm_kernel_page_size) *iosw_ref_vm_kernel_page_size = 16384;
    if (iosw_ref_vm_kernel_page_shift) *iosw_ref_vm_kernel_page_shift = 14;
    if (iosw_ref_vm_kernel_page_mask) *iosw_ref_vm_kernel_page_mask = 0x3fff;
    if (iosw_ref__current_pid) *iosw_ref__current_pid = (int32_t)sys0(SYS_getpid);
    if (iosw_ref_errno) *iosw_ref_errno = 0;

    /* Map Darwin _COMM_PAGE64_RO_ADDRESS (0xfffff4000, 32 KiB up to 0xfffffc000)
     * Apple libraries read _COMM_PAGE_DEV_FIRM at 0xfffff4084.
     */
    void *ro_page = sys_mmap((void *)0xfffff4000, 0x8000, 3 /* PROT_READ|PROT_WRITE */,
                             0x22 /* MAP_PRIVATE|MAP_ANON|MAP_FIXED */, -1, 0);
    if ((long)ro_page > 0) {
        const char *cp = (const char *)0xfffffc000;
        char *dst = (char *)ro_page;
        for (int i = 0; i < 4096; i++) dst[i] = cp[i];
    }

    if (lsk_log) sys_write(2, "[lsk] __libkernel_init returning\n", 33);
}

/* Mach-O: ___libkernel_init_late */
void __libkernel_init_late(const void *arg) {
    (void)arg;
    /* iOS 26's libSystem never calls this; ipc.c calls it once libdispatch is live. */
    static int done;
    if (__atomic_exchange_n(&done, 1, __ATOMIC_ACQ_REL)) return;
    ensure_quit_signal();
    hangwd_init(lsk_getenv("IOSWINE_HANG_WD"), lsk_getenv("IOSWINE_HANG_WD_STACK"));
    const char *layers = lsk_getenv("IOSWINE_CA_LAYERS");
    int layer_mode = layers && layers[0] == '1' && !layers[1];
    if (layer_mode) snapshot_init(); /* main-queue capture and opt-in touch, independent of CPU snapshots */
    else snapshot_init_late(lsk_getenv("IOSWINE_SNAPSHOT"), lsk_getenv("IOSWINE_RENDERS_LOCALLY"));
    /* carender (019 lane 03): vsync-driven render engine. Strict
     * no-op unless IOSWINE_CARENDER=1. Runs after snapshot_init so
     * the snapshot fallback path is available to the engine. */
    {
        const char *ca = lsk_getenv("IOSWINE_CARENDER");
        if (!layer_mode && ca && ca[0] == '1' && ca[1] == '\0') {
            extern void carender_init(void);
            carender_init();
        }
    }
    /* cadisplay-link (021 lane 02): CADisplayLink hooks. Runs
     * unconditionally (the app can create a display link on any
     * run) and before the app's main thread starts, so the first
     * factory call already goes to the hook. The install itself
     * is all-or-nothing and no-ops when the class or a runtime
     * symbol is missing; IOSWINE_NO_CADISPLAYLINK=1 disables it. */
    {
        extern int cadisplay_link_install_hooks(void);
        cadisplay_link_install_hooks();
    }
    /* tuikb-validate (067 lane 09, second round): validate
     * TUIKBGraphSerialization's _deserializationCache after every
     * objectForOffset: call and log the first corrupt step. This is
     * a DEBUG bisect tool, OFF by default; it only installs when
     * IOSWINE_TUIKB_VALIDATE=1, and IOSWINE_NO_TUIKB_VALIDATE=1
     * disables it. */
    {
        extern int tuikb_validate_install_hooks(void);
        tuikb_validate_install_hooks();
    }
    /* tuikb-lock (067 lane 05): serialize TUIKBGraphSerialization's
     * _deserializationCache (the decoded-object cache behind the
     * keyboard layout decode). Runs unconditionally (the keyboard
     * can decode a layout on any run) and before the app's main
     * thread starts, so the first decode already goes through the
     * wrapper. The install is all-or-nothing and no-ops when the
     * class or a runtime symbol is missing;
     * IOSWINE_NO_TUIKB_LOCK=1 disables it. */
    {
        extern int tuikb_lock_install_hooks(void);
        tuikb_lock_install_hooks();
    }
    /* mainscreen (067 lane 06): retry the +[UIScreen mainScreen]
     * hook install (first attempted in __libkernel_init). The
     * install is a no-op when already installed. */
    {
        extern int mainscreen_install_hooks(void);
        mainscreen_install_hooks();
    }
    /* AppTrackingTransparency / AdSupport & CoreLocation compatibility hooks.
     * Install immediately if frameworks are already loaded, and arm lazy
     * objc_addLoadImageFunc watchers for frameworks loaded later. */
    {
        extern int att_tracking_install_hooks(void);
        extern int corelocation_install_hooks(void);
        extern int bg_urlsession_install_hooks(void);
        att_tracking_install_hooks();
        corelocation_install_hooks();
        bg_urlsession_install_hooks();
        rn_trace_install_hooks();
    }
    /* Permission / attestation hooks (W13): DeviceCheck, App Attest,
     * UserNotifications, APNs registration, AVFoundation, LocalAuthentication,
     * Contacts, EventKit, StoreKit canMakePayments. Completions always run
     * asynchronously; frameworks loaded later are hooked through the
     * objc_addLoadImageFunc watcher. IOSWINE_NO_TCC_HOOKS=1 disables it. */
    {
        extern int tcc_hooks_install(void);
        tcc_hooks_install();
    }
    /* UTType tag lookups (085): +[UTType typeWithFilenameExtension:
     * conformingToType:] needs the LaunchServices database and returns
     * nil without it; fill nil answers from the app's declared types,
     * core types, or a dyn.a type as iOS does.
     * IOSWINE_NO_UTTYPE_FALLBACK=1 disables it. */
    {
        extern int uttype_registry_install_hooks(void);
        uttype_registry_install_hooks();
    }
    /* -[UIApplication canOpenURL:] (lsd_open_hooks.c): answered locally
     * instead of a failing com.apple.lsd.open round trip per probe.
     * IOSWINE_NO_CANOPENURL_HOOK=1 disables it. */
    {
        extern int lsd_open_hooks_install(void);
        lsd_open_hooks_install();
    }
    /* NSURLVolumeAvailableCapacityFor{Important,Opportunistic}UsageKey
     * without com.apple.cache_delete (volume_space.c). */
    {
        extern int volume_space_install(void);
        volume_space_install();
    }
    /* [gap] telemetry (w30): uncaught NSException and unrecognized
     * selectors, logged then passed to the original handlers unchanged.
     * IOSWINE_GAP_LOG=0 skips the install. */
    {
        extern int gap_objc_install(void);
        gap_objc_install();
    }
}

/* Mach-O: ___libkernel_init_after_boot_tasks */
void __libkernel_init_after_boot_tasks(const void *arg) {
    (void)arg;
}

/* Mach-O: ___libkernel_platform_init */
void __libkernel_platform_init(const void *arg) {
    (void)arg;
}

/* Mach-O: ___libkernel_voucher_init */
extern const uintptr_t *g_voucher_table;
int __libkernel_voucher_init(const void *arg) {
    g_voucher_table = (const uintptr_t *)arg;
    return 0;
}
