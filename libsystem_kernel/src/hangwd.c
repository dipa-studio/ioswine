/* hangwd: opt-in main-thread hang watchdog. See hangwd.h. */
#define HANGWD_IMPL 1
#include "hangwd.h"
#include <stddef.h>
#include <stdint.h>

#ifdef HANGWD_HOST_TEST
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
int g_hangwd_out_fd = 2;
static long hw_gettid(void) { return syscall(SYS_gettid); }
static long hw_getpid(void) { return getpid(); }
static uint64_t hw_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
static void hw_write(const char *p, size_t n) { (void)!write(g_hangwd_out_fd, p, n); }
static long hw_read_file(const char *path, char *buf, long cap) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    long n = read(fd, buf, (size_t)cap);
    close(fd);
    return n;
}
static void hw_sleep_ns(uint64_t ns) {
    struct timespec ts = { (time_t)(ns / 1000000000ull), (long)(ns % 1000000000ull) };
    nanosleep(&ts, NULL);
}
static void hw_tgkill(long pid, long tid, int sig) { syscall(SYS_tgkill, pid, tid, sig); }
static long g_main_tid;
static int hw_is_main(void) { return hw_gettid() == g_main_tid; }
static void hw_mark_main(void) { g_main_tid = hw_gettid(); }
static void *hw_thread_entry(void *arg) {
    void (*fn)(void) = (void (*)(void))arg;
    fn();
    return NULL;
}
static int hw_spawn(void (*fn)(void)) {
    pthread_t t;
    sigset_t all, old;
    sigfillset(&all);
    pthread_sigmask(SIG_BLOCK, &all, &old);
    int rc = pthread_create(&t, NULL, hw_thread_entry, (void *)fn);
    pthread_sigmask(SIG_SETMASK, &old, NULL);
    if (rc == 0) pthread_detach(t);
    return rc == 0 ? 0 : -1;
}
static int hw_ulock(long tid, uint32_t *op, uint64_t *addr) { (void)tid; (void)op; (void)addr; return 0; }
#else
#include "linux.h"
#include "thread_debug.h"
static long hw_gettid(void) { return sys0(SYS_gettid); }
static long hw_getpid(void) { return sys0(SYS_getpid); }
static uint64_t hw_now_ns(void) {
    uint64_t cnt, frq;
    __asm__ volatile("isb; mrs %0, cntvct_el0" : "=r"(cnt));
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frq));
    if (!frq) frq = 24000000;
    return cnt / frq * 1000000000ull + (cnt % frq) * 1000000000ull / frq; /* no __udivti3 in the lsk */
}
static void hw_write(const char *p, size_t n) { sys_write(2, p, n); }
static long hw_read_file(const char *path, char *buf, long cap) {
    long fd = sys4(SYS_openat, AT_FDCWD, (long)path, O_RDONLY, 0);
    if (fd < 0) return -1;
    long n = sys3(SYS_read, fd, (long)buf, cap);
    sys1(SYS_close, fd);
    return n;
}
static void hw_sleep_ns(uint64_t ns) {
    long ts[2] = { (long)(ns / 1000000000ull), (long)(ns % 1000000000ull) };
    sys2(SYS_nanosleep, (long)ts, 0);
}
static void hw_tgkill(long pid, long tid, int sig) { sys3(131 /* tgkill */, pid, tid, sig); }
static uint64_t g_main_tpidr;
static inline uint64_t hw_tpidr(void) {
    uint64_t t;
    __asm__ volatile("mrs %0, tpidr_el0" : "=r"(t));
    return t;
}
static int hw_is_main(void) { return hw_tpidr() == g_main_tpidr; }
static void hw_mark_main(void) { g_main_tpidr = hw_tpidr(); }

/* Raw clone: the child starts on its own stack with fn/arg at [sp], runs fn
 * and exits the thread. It inherits the parent's (all-blocked) signal mask. */
__asm__(
".text\n"
".p2align 2\n"
"___iosw_hangwd_clone:\n"
"    mov  x8, #220\n"
"    svc  #0\n"
"    cbz  x0, 1f\n"
"    ret\n"
"1:\n"
"    ldr  x16, [sp]\n"
"    blr  x16\n"
"    mov  x0, #0\n"
"    mov  x8, #93\n"
"    svc  #0\n"
"    b    .\n"
);
extern long __iosw_hangwd_clone(unsigned long flags, void *newsp, int *ptid, unsigned long tls, int *ctid)
    __asm__("___iosw_hangwd_clone");
static uint64_t g_wd_tls[64] __attribute__((aligned(16)));
static int hw_spawn(void (*fn)(void)) {
    const size_t sz = 128 * 1024;
    uint8_t *stk = sys_mmap(0, sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if ((long)stk < 0 && (long)stk > -4096) return -1;
    uint64_t *sp = (uint64_t *)(stk + sz - 64);
    uint64_t raw = (uint64_t)fn;
    __asm__ volatile("xpaci %0" : "+r"(raw));
    sp[0] = raw;
    uint64_t all = ~0ull, old = 0;
    sys4(SYS_rt_sigprocmask, 0 /* SIG_BLOCK */, (long)&all, (long)&old, 8);
    /* CLONE_VM|FS|FILES|SIGHAND|THREAD|SYSVSEM|SETTLS */
    long r = __iosw_hangwd_clone(0x100 | 0x200 | 0x400 | 0x800 | 0x10000 | 0x40000 | 0x80000, sp, 0,
                                 (unsigned long)&g_wd_tls[32], 0);
    sys4(SYS_rt_sigprocmask, 2 /* SIG_SETMASK */, (long)&old, 0, 8);
    return r < 0 ? -1 : 0;
}
static int hw_ulock(long tid, uint32_t *op, uint64_t *addr) {
    struct ulock_dbg d;
    if (!lsk_ulock_dbg_read((unsigned)(tid & 63), &d) || d.tid != tid) return 0;
    *op = d.op;
    *addr = d.addr;
    return 1;
}
#endif

HANGWD_DECL volatile int g_hangwd_armed;
static uint64_t g_thr_ms = 150;
static int g_stack = 1;

/* Shared between the main thread (writer) and the watchdog (reader). */
static volatile uint64_t g_busy_since;   /* 0 while idle in the run loop */
static volatile uint64_t g_episode;      /* bumped when a busy episode starts */
static volatile uint64_t g_reported_ep;  /* last episode the watchdog reported */
static volatile uint64_t g_iters;        /* run loop waits so far */
static volatile uint32_t g_rpc_remote, g_rpc_id;
static volatile uint64_t g_rpc_since;
static int g_last_class;                 /* main thread only */
static volatile uint32_t g_reports;

/* ---------------------------------------------------------------- formatting */

struct hbuf { char d[320]; size_t n; };
static void hb_str(struct hbuf *b, const char *s) { while (*s && b->n < sizeof b->d - 1) b->d[b->n++] = *s++; }
static void hb_dec(struct hbuf *b, uint64_t v) {
    char t[24]; int k = 0;
    do { t[k++] = (char)('0' + v % 10); v /= 10; } while (v);
    while (k && b->n < sizeof b->d - 1) b->d[b->n++] = t[--k];
}
static void hb_hex(struct hbuf *b, uint64_t v) {
    char t[17]; int k = 0;
    hb_str(b, "0x");
    do { t[k++] = "0123456789abcdef"[v & 15]; v >>= 4; } while (v);
    while (k && b->n < sizeof b->d - 1) b->d[b->n++] = t[--k];
}
static void hb_flush(struct hbuf *b) { b->d[b->n++] = '\n'; hw_write(b->d, b->n); b->n = 0; }

/* ---------------------------------------------------------------- pure helpers */

int hangwd_classify(uint32_t option, uint32_t timeout) {
    const uint32_t SEND = 0x1, RCV = 0x2, RCV_TIMEOUT = 0x100;
    if (!(option & RCV)) return HANGWD_MSG_OTHER;
    if (option & SEND) return HANGWD_MSG_RPC;
    if ((option & RCV_TIMEOUT) && timeout == 0) return HANGWD_MSG_OTHER; /* poll */
    return HANGWD_MSG_IDLE;
}

static int skip_field(const char **p, const char *end) {
    while (*p < end && **p == ' ') (*p)++;
    if (*p >= end) return -1;
    while (*p < end && **p != ' ') (*p)++;
    return 0;
}

static uint64_t parse_u(const char **p, const char *end, int base) {
    uint64_t v = 0;
    while (*p < end && **p == ' ') (*p)++;
    if (base == 16 && *p + 1 < end && (*p)[0] == '0' && (*p)[1] == 'x') *p += 2;
    for (; *p < end; (*p)++) {
        char c = **p;
        int d = (c >= '0' && c <= '9') ? c - '0' : (base == 16 && c >= 'a' && c <= 'f') ? c - 'a' + 10 : -1;
        if (d < 0) break;
        v = v * (uint64_t)base + (uint64_t)d;
    }
    return v;
}

int hangwd_parse_stat(const char *buf, long len, char *state, uint64_t *ticks) {
    if (len <= 0) return -1;
    const char *end = buf + len, *p = end;
    /* comm may contain spaces and ')': the state follows the LAST ')' */
    while (p > buf && p[-1] != ')') p--;
    if (p == buf || p + 2 > end) return -1;
    p++; /* space */
    *state = *p;
    /* fields after the state: ppid(4) pgrp sid tty tpgid flags minflt cminflt majflt cmajflt utime(14) stime(15) */
    p++;
    for (int f = 4; f < 14; f++)
        if (skip_field(&p, end)) return -1;
    uint64_t ut = parse_u(&p, end, 10);
    uint64_t st = parse_u(&p, end, 10);
    *ticks = ut + st;
    return 0;
}

int hangwd_parse_syscall(const char *buf, long len, long *nr, uint64_t args[3], uint64_t *pc) {
    if (len <= 0) return -1;
    const char *p = buf, *end = buf + len;
    if (len >= 7 && buf[0] == 'r' && buf[1] == 'u') { *nr = -1; return 0; } /* "running" */
    int neg = 0;
    if (p < end && *p == '-') { neg = 1; p++; }
    *nr = (long)parse_u(&p, end, 10);
    if (neg) *nr = -*nr;
    uint64_t v[8] = {0};
    int k = 0;
    while (k < 8 && p < end && *p == ' ') v[k++] = parse_u(&p, end, 16);
    for (int i = 0; i < 3; i++) args[i] = v[i];
    *pc = k >= 8 ? v[7] : 0;
    return 0;
}

/* ---------------------------------------------------------------- main thread hooks */

void hangwd_msg_begin(uint32_t option, uint32_t timeout, uint32_t remote, uint32_t msgh_id) {
    if (!hw_is_main()) return;
    int c = hangwd_classify(option, timeout);
    g_last_class = c;
    if (c == HANGWD_MSG_IDLE) {
        uint64_t since = __atomic_load_n(&g_busy_since, __ATOMIC_RELAXED);
        g_iters++;
        if (since) {
            uint64_t ep = g_episode;
            __atomic_store_n(&g_busy_since, 0, __ATOMIC_RELEASE);
            if (__atomic_load_n(&g_reported_ep, __ATOMIC_ACQUIRE) == ep) {
                struct hbuf b = { .n = 0 };
                hb_str(&b, "[hang] main recovered busy=");
                hb_dec(&b, (hw_now_ns() - since) / 1000000u);
                hb_str(&b, "ms n=");
                hb_dec(&b, ep);
                hb_flush(&b);
            }
        }
    } else if (c == HANGWD_MSG_RPC) {
        g_rpc_remote = remote;
        g_rpc_id = msgh_id;
        __atomic_store_n(&g_rpc_since, hw_now_ns(), __ATOMIC_RELEASE);
    }
}

void hangwd_msg_end(void) {
    if (!hw_is_main()) return;
    if (g_last_class == HANGWD_MSG_IDLE) {
        g_episode++;
        __atomic_store_n(&g_busy_since, hw_now_ns() | 1, __ATOMIC_RELEASE);
    } else if (g_last_class == HANGWD_MSG_RPC) {
        __atomic_store_n(&g_rpc_since, 0, __ATOMIC_RELEASE);
    }
    g_last_class = HANGWD_MSG_OTHER;
}

/* ---------------------------------------------------------------- watchdog thread */

static char g_stat_path[64], g_sys_path[64];
static long g_pid, g_mtid;

static void build_path(char *dst, long pid, long tid, const char *leaf) {
    struct hbuf b = { .n = 0 };
    hb_str(&b, "/proc/");
    hb_dec(&b, (uint64_t)pid);
    hb_str(&b, "/task/");
    hb_dec(&b, (uint64_t)tid);
    hb_str(&b, "/");
    hb_str(&b, leaf);
    for (size_t i = 0; i < b.n && i < 63; i++) dst[i] = b.d[i];
    dst[b.n < 63 ? b.n : 63] = 0;
}

static int read_stat(char *state, uint64_t *ticks) {
    char buf[512];
    long n = hw_read_file(g_stat_path, buf, sizeof buf);
    return hangwd_parse_stat(buf, n, state, ticks);
}

static void report(uint64_t busy_ms, uint64_t ep, uint64_t ticks0) {
    struct hbuf b = { .n = 0 };
    char st = '?';
    uint64_t ticks = ticks0;
    read_stat(&st, &ticks);
    hb_str(&b, "[hang] main busy=");
    hb_dec(&b, busy_ms);
    hb_str(&b, "ms state=");
    char s2[2] = { st, 0 };
    hb_str(&b, s2);
    hb_str(&b, " cpu=");
    hb_dec(&b, (ticks - ticks0) * 10); /* USER_HZ = 100 */
    hb_str(&b, "ms");
    char sbuf[256];
    long n = hw_read_file(g_sys_path, sbuf, sizeof sbuf);
    long nr; uint64_t a[3], pc;
    if (hangwd_parse_syscall(sbuf, n, &nr, a, &pc) == 0) {
        if (nr < 0) {
            hb_str(&b, " sys=running");
        } else {
            hb_str(&b, " sys=");
            hb_dec(&b, (uint64_t)nr);
            hb_str(&b, " a0="); hb_hex(&b, a[0]);
            hb_str(&b, " a1="); hb_hex(&b, a[1]);
            hb_str(&b, " a2="); hb_hex(&b, a[2]);
            hb_str(&b, " pc="); hb_hex(&b, pc);
        }
    }
    uint64_t rs = __atomic_load_n(&g_rpc_since, __ATOMIC_ACQUIRE);
    if (rs) {
        hb_str(&b, " rpc="); hb_hex(&b, g_rpc_remote);
        hb_str(&b, "/"); hb_hex(&b, g_rpc_id);
        hb_str(&b, " age=");
        hb_dec(&b, (hw_now_ns() - rs) / 1000000u);
        hb_str(&b, "ms");
    }
    uint32_t op; uint64_t addr;
    if (hw_ulock(g_mtid, &op, &addr)) {
        hb_str(&b, " ulock="); hb_hex(&b, op);
        hb_str(&b, "@"); hb_hex(&b, addr);
    }
    hb_str(&b, " n=");
    hb_dec(&b, ep);
    hb_flush(&b);
}

static void watchdog_main(void) {
    uint64_t period = g_thr_ms * 1000000ull / 4;
    if (period < 10000000ull) period = 10000000ull;
    uint64_t cur_ep = 0, next_ms = 0, ticks0 = 0;
    uint64_t win_start = hw_now_ns(), win_busy = 0, win_max = 0, win_iters0 = g_iters;
    for (;;) {
        hw_sleep_ns(period);
        uint64_t now = hw_now_ns();
        uint64_t since = __atomic_load_n(&g_busy_since, __ATOMIC_ACQUIRE);
        uint64_t ep = g_episode;
        if (since) {
            win_busy += period;
            uint64_t ms = (now - since) / 1000000u;
            if (ms > win_max) win_max = ms;
        }
        if (now - win_start >= 1000000000ull) {
            if (win_busy * 2 > now - win_start && g_reports < HANGWD_MAX_REPORTS) {
                struct hbuf b = { .n = 0 };
                hb_str(&b, "[hang-sum] busy~");
                hb_dec(&b, win_busy / 1000000u);
                hb_str(&b, "ms/");
                hb_dec(&b, (now - win_start) / 1000000u);
                hb_str(&b, "ms longest=");
                hb_dec(&b, win_max);
                hb_str(&b, "ms waits=");
                hb_dec(&b, g_iters - win_iters0);
                hb_flush(&b);
                g_reports++;
            }
            win_start = now; win_busy = 0; win_max = 0; win_iters0 = g_iters;
        }
        if (!since || now < since) continue;
        if (ep != cur_ep) {
            char st;
            cur_ep = ep;
            next_ms = g_thr_ms;
            ticks0 = 0;
            read_stat(&st, &ticks0);
        }
        uint64_t busy_ms = (now - since) / 1000000u;
        if (busy_ms < next_ms || g_reports >= HANGWD_MAX_REPORTS) continue;
        int first = __atomic_load_n(&g_reported_ep, __ATOMIC_ACQUIRE) != ep;
        report(busy_ms, ep, ticks0);
        g_reports++;
        __atomic_store_n(&g_reported_ep, ep, __ATOMIC_RELEASE);
        if (first && g_stack) hw_tgkill(g_pid, g_mtid, 12 /* SIGUSR2: [lsk DUMP] frames */);
        next_ms = hangwd_next_report(next_ms);
        while (next_ms <= busy_ms) next_ms = hangwd_next_report(next_ms);
    }
}

void hangwd_init(const char *spec, const char *stack_spec) {
    if (!spec || !spec[0] || (spec[0] == '0' && !spec[1]) || g_hangwd_armed) return;
    uint64_t ms = 0;
    for (const char *p = spec; *p >= '0' && *p <= '9'; p++) ms = ms * 10 + (uint64_t)(*p - '0');
    if (ms < 20) ms = 150;
    g_thr_ms = ms;
    g_stack = !(stack_spec && stack_spec[0] == '0');
    hw_mark_main();
    g_pid = hw_getpid();
    g_mtid = hw_gettid();
    build_path(g_stat_path, g_pid, g_mtid, "stat");
    build_path(g_sys_path, g_pid, g_mtid, "syscall");
    g_episode = 1;
    __atomic_store_n(&g_busy_since, hw_now_ns() | 1, __ATOMIC_RELEASE); /* launch counts as busy */
    struct hbuf b = { .n = 0 };
    if (hw_spawn(watchdog_main) != 0) {
        hb_str(&b, "[hang] watchdog: thread start failed");
        hb_flush(&b);
        return;
    }
    __atomic_store_n(&g_hangwd_armed, 1, __ATOMIC_RELEASE);
    hb_str(&b, "[hang] watchdog armed threshold=");
    hb_dec(&b, ms);
    hb_str(&b, "ms stack=");
    hb_dec(&b, (uint64_t)g_stack);
    hb_flush(&b);
}
