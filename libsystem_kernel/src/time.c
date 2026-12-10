#ifndef TIME_HOST_TEST
#include "linux.h"
#endif
#include "errno.h"
#include <stdint.h>
#include <stddef.h>

#define KERN_SUCCESS          0
#define KERN_INVALID_ARGUMENT 4
#define KERN_ABORTED          14
#define KERN_NOT_SUPPORTED    46

/* Darwin <time.h> clockid_t values (different from Linux!). */
#define DARWIN_CLOCK_REALTIME             0
#define DARWIN_CLOCK_MONOTONIC_RAW        4
#define DARWIN_CLOCK_MONOTONIC_RAW_APPROX 5
#define DARWIN_CLOCK_MONOTONIC            6
#define DARWIN_CLOCK_UPTIME_RAW           8
#define DARWIN_CLOCK_UPTIME_RAW_APPROX    9
#define DARWIN_CLOCK_PROCESS_CPUTIME_ID   12
#define DARWIN_CLOCK_THREAD_CPUTIME_ID    16

/* Linux <linux/time.h> clock IDs. */
#define LINUX_CLOCK_REALTIME              0
#define LINUX_CLOCK_MONOTONIC             1
#define LINUX_CLOCK_PROCESS_CPUTIME_ID    2
#define LINUX_CLOCK_THREAD_CPUTIME_ID     3
#define LINUX_CLOCK_MONOTONIC_RAW         4
#define LINUX_CLOCK_BOOTTIME              7

/* XNU <mach/clock_types.h> clock IDs and sleep types. */
#define DARWIN_SYSTEM_CLOCK               0
#define DARWIN_CALENDAR_CLOCK             1
#define DARWIN_TIME_RELATIVE              0
#define DARWIN_TIME_ABSOLUTE              1
#define DARWIN_CLOCK_GET_TIME_RES         1

/* High sentinel port names that do not collide with ipc.c dynamic ports. */
#define LSK_CLOCK_PORT_SYSTEM             0x7f000403U
#define LSK_CLOCK_PORT_CALENDAR           0x7f000404U
#define LSK_CLOCK_PORT_LEGACY             0x403U

#ifdef TIME_HOST_TEST
#define LSK_ASM(sym)
#else
#define LSK_ASM(sym) __asm__(sym)
#endif

struct mach_timebase_info {
    uint32_t numer;
    uint32_t denom;
};
typedef struct mach_timebase_info *mach_timebase_info_t;

struct timeval {
    int64_t tv_sec;
    int32_t tv_usec;
    int32_t _pad;
};
_Static_assert(sizeof(struct timeval) == 16, "Darwin LP64 timeval must be 16 bytes");

struct timespec {
    int64_t tv_sec;
    int64_t tv_nsec;
};
_Static_assert(sizeof(struct timespec) == 16, "Darwin LP64 timespec must be 16 bytes");

struct mach_timespec {
    uint32_t tv_sec;
    uint32_t tv_nsec;
};

#ifdef TIME_HOST_TEST
extern uint64_t time_test_cntvct(void);
extern uint64_t time_test_cntfrq(void);
extern uint64_t time_test_boottime_usec(void);
extern long time_test_sys_clock_gettime(int linux_clk_id, struct timespec *tp);
extern long time_test_sys_gettimeofday(void *tv, void *tz);
extern long time_test_sys_nanosleep(const struct timespec *req, struct timespec *rem);
extern long time_test_sys_clock_nanosleep(int linux_clk_id, int flags,
                                          const struct timespec *req, struct timespec *rem);

static inline uint64_t time_read_cntvct(void) { return time_test_cntvct(); }
static inline uint64_t time_read_cntfrq(void) { return time_test_cntfrq(); }
static inline uint64_t time_read_boottime_usec(void) { return time_test_boottime_usec(); }
static inline long time_sys_clock_gettime(int lclk, struct timespec *tp) {
    return time_test_sys_clock_gettime(lclk, tp);
}
static inline long time_sys_gettimeofday(void *tv, void *tz) {
    return time_test_sys_gettimeofday(tv, tz);
}
static inline long time_sys_nanosleep(const struct timespec *req, struct timespec *rem) {
    return time_test_sys_nanosleep(req, rem);
}
static inline long time_sys_clock_nanosleep(int lclk, int flags,
                                            const struct timespec *req, struct timespec *rem) {
    return time_test_sys_clock_nanosleep(lclk, flags, req, rem);
}
#else
static inline uint64_t time_read_cntvct(void) {
    uint64_t val;
    __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(val));
    return val;
}
static inline uint64_t time_read_cntfrq(void) {
    uint64_t frq;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frq));
    return frq;
}
static inline uint64_t time_read_boottime_usec(void) {
    uint64_t *p = (uint64_t *)0xfffffc0a0;
    return *p;
}
static inline long time_sys_clock_gettime(int lclk, struct timespec *tp) {
    return sys2(SYS_clock_gettime, lclk, (long)tp);
}
static inline long time_sys_gettimeofday(void *tv, void *tz) {
    return sys2(SYS_gettimeofday, (long)tv, (long)tz);
}
static inline long time_sys_nanosleep(const struct timespec *req, struct timespec *rem) {
    return sys2(SYS_nanosleep, (long)req, (long)rem);
}
static inline long time_sys_clock_nanosleep(int lclk, int flags,
                                            const struct timespec *req, struct timespec *rem) {
    return sys4(SYS_clock_nanosleep, lclk, flags, (long)req, (long)rem);
}
#endif

static int darwin_to_linux_clockid(int clk_id) {
    switch (clk_id) {
        case DARWIN_CLOCK_REALTIME:             return LINUX_CLOCK_REALTIME;
        /* Internal compatibility: cadisplay.c passes Linux CLOCK_MONOTONIC (1). */
        case 1:                                 return LINUX_CLOCK_MONOTONIC;
        case DARWIN_CLOCK_MONOTONIC:            return LINUX_CLOCK_BOOTTIME;
        case DARWIN_CLOCK_PROCESS_CPUTIME_ID:   return LINUX_CLOCK_PROCESS_CPUTIME_ID;
        case DARWIN_CLOCK_THREAD_CPUTIME_ID:    return LINUX_CLOCK_THREAD_CPUTIME_ID;
        default:                                return -1;
    }
}

uint64_t lsk_mach_absolute_time(void) LSK_ASM("_mach_absolute_time");
uint64_t lsk_mach_absolute_time(void) {
    return time_read_cntvct();
}

/* mach_continuous_time counts sleep (CLOCK_BOOTTIME) and mach_absolute_time
 * does not (CLOCK_MONOTONIC). Apps read both back to back and trap if
 * continuous < absolute (Gemini), so keep the sleep offset at least 1 s (a
 * preempted reader of c-then-a must not see a borrow), at most half the
 * counter, and never let it shrink. */
static uint64_t g_sleep_ticks;

static uint64_t time_sleep_ticks(uint64_t cnt) {
    uint64_t frq = time_read_cntfrq();
    if (frq == 0) frq = 24000000ULL;
    uint64_t ticks = frq;
    struct timespec bt, mt;
    if (time_sys_clock_gettime(LINUX_CLOCK_BOOTTIME, &bt) == 0 &&
        time_sys_clock_gettime(LINUX_CLOCK_MONOTONIC, &mt) == 0) {
        int64_t ns = (bt.tv_sec - mt.tv_sec) * 1000000000LL + (bt.tv_nsec - mt.tv_nsec);
        if (ns > 0) {
            uint64_t u = (uint64_t)ns;
            uint64_t real = (u / 1000000000ULL) * frq + (u % 1000000000ULL) * frq / 1000000000ULL;
            if (real > ticks) ticks = real;
        }
    }
    uint64_t prev = __atomic_load_n(&g_sleep_ticks, __ATOMIC_RELAXED);
    while (ticks > prev &&
           !__atomic_compare_exchange_n(&g_sleep_ticks, &prev, ticks, 1,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
    }
    if (prev > ticks) ticks = prev;
    if (ticks > cnt / 2) ticks = cnt / 2;
    return ticks;
}

uint64_t lsk_mach_continuous_time(void) LSK_ASM("_mach_continuous_time");
uint64_t lsk_mach_continuous_time(void) {
    uint64_t cnt = lsk_mach_absolute_time();
    return cnt + time_sleep_ticks(cnt);
}

uint64_t lsk_mach_approximate_time(void) LSK_ASM("_mach_approximate_time");
uint64_t lsk_mach_approximate_time(void) {
    return lsk_mach_absolute_time();
}

uint64_t lsk_mach_continuous_approximate_time(void) LSK_ASM("_mach_continuous_approximate_time");
uint64_t lsk_mach_continuous_approximate_time(void) {
    return lsk_mach_continuous_time();
}

uint64_t lsk_mach_boottime_usec(void) LSK_ASM("_mach_boottime_usec");
uint64_t lsk_mach_boottime_usec(void) {
    return time_read_boottime_usec();
}

static uint64_t gcd(uint64_t a, uint64_t b) {
    while (b != 0) {
        uint64_t t = b;
        b = a % b;
        a = t;
    }
    return a;
}

int lsk_mach_timebase_info(mach_timebase_info_t info) LSK_ASM("_mach_timebase_info");
int lsk_mach_timebase_info(mach_timebase_info_t info) {
    if (!info) return KERN_INVALID_ARGUMENT;
    uint64_t frq = time_read_cntfrq();
    if (frq == 0) frq = 24000000ULL; /* Fallback 24 MHz */
    uint64_t g = gcd(1000000000ULL, frq);
    uint64_t num = 1000000000ULL / g;
    uint64_t den = frq / g;
    while (num > UINT32_MAX || den > UINT32_MAX) {
        num >>= 1;
        den >>= 1;
    }
    if (num == 0) num = 1;
    if (den == 0) den = 1;
    info->numer = (uint32_t)num;
    info->denom = (uint32_t)den;
    return KERN_SUCCESS;
}

int lsk_mach_timebase_info_trap(mach_timebase_info_t info) LSK_ASM("_mach_timebase_info_trap");
int lsk_mach_timebase_info_trap(mach_timebase_info_t info) {
    return lsk_mach_timebase_info(info);
}

int lsk_mach_wait_until(uint64_t deadline) LSK_ASM("_mach_wait_until");
int lsk_mach_wait_until(uint64_t deadline) {
    uint64_t now = lsk_mach_absolute_time();
    if (deadline > now) {
        struct mach_timebase_info tb;
        lsk_mach_timebase_info(&tb);
        uint64_t delta_ticks = deadline - now;
        /* Overflow-safe (delta_ticks * tb.numer) / tb.denom without __udivti3. */
        uint64_t q = delta_ticks / tb.denom;
        uint64_t r = delta_ticks % tb.denom;
        uint64_t p1;
        uint64_t delta_ns;
        uint64_t rem_ns = (r * (uint64_t)tb.numer) / tb.denom;
        if (__builtin_mul_overflow(q, (uint64_t)tb.numer, &p1) ||
            __builtin_add_overflow(p1, rem_ns, &delta_ns)) {
            delta_ns = UINT64_MAX;
        }
        struct timespec req, rem;
        req.tv_sec = (int64_t)(delta_ns / 1000000000ULL);
        req.tv_nsec = (int64_t)(delta_ns % 1000000000ULL);
        long ret = time_sys_nanosleep(&req, &rem);
        if (ret == -4 /* -EINTR */) return KERN_ABORTED;
    }
    return KERN_SUCCESS;
}

int lsk_mach_get_times(uint64_t *absolute_time, uint64_t *continuous_time, struct timespec *tp) LSK_ASM("_mach_get_times");
int lsk_mach_get_times(uint64_t *absolute_time, uint64_t *continuous_time, struct timespec *tp) {
    uint64_t now = lsk_mach_absolute_time();
    if (absolute_time) *absolute_time = now;
    if (continuous_time) *continuous_time = now + time_sleep_ticks(now);
    if (tp) {
        long ret = time_sys_clock_gettime(LINUX_CLOCK_REALTIME, tp);
        if (ret < 0) {
            set_errno(linux_to_darwin_errno(ret));
            return -1;
        }
    }
    return 0;
}

int lsk_gettimeofday(struct timeval *tv, void *tz) LSK_ASM("_gettimeofday");
int lsk_gettimeofday(struct timeval *tv, void *tz) {
    long ret = time_sys_gettimeofday(tv, tz);
    if (ret < 0) {
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    return 0;
}

int lsk_gettimeofday_m(struct timeval *tv, void *tz) LSK_ASM("___gettimeofday");
int lsk_gettimeofday_m(struct timeval *tv, void *tz) {
    return lsk_gettimeofday(tv, tz);
}

int lsk_commpage_gettimeofday(struct timeval *tv) LSK_ASM("___commpage_gettimeofday");
int lsk_commpage_gettimeofday(struct timeval *tv) {
    return lsk_gettimeofday(tv, 0);
}

/* Apple Libc gen/clock_gettime.c: the RAW and UPTIME clocks are Mach time
 * scaled by the timebase, MONOTONIC_RAW(_APPROX) from mach_continuous_time
 * and UPTIME_RAW(_APPROX) from mach_absolute_time. They must agree with
 * converted Mach ticks, not merely tick at the same rate. */
static int time_mach_clock_ns(int clk_id, uint64_t *ns_out) {
    uint64_t ticks;
    switch (clk_id) {
        case DARWIN_CLOCK_MONOTONIC_RAW:        ticks = lsk_mach_continuous_time(); break;
        case DARWIN_CLOCK_MONOTONIC_RAW_APPROX: ticks = lsk_mach_continuous_approximate_time(); break;
        case DARWIN_CLOCK_UPTIME_RAW:           ticks = lsk_mach_absolute_time(); break;
        case DARWIN_CLOCK_UPTIME_RAW_APPROX:    ticks = lsk_mach_approximate_time(); break;
        default:                                return 0;
    }
    struct mach_timebase_info tb;
    lsk_mach_timebase_info(&tb);
    uint64_t q = ticks / tb.denom, r = ticks % tb.denom, ns;
    if (__builtin_mul_overflow(q, (uint64_t)tb.numer, &ns) ||
        __builtin_add_overflow(ns, r * tb.numer / tb.denom, &ns)) {
        ns = UINT64_MAX;
    }
    *ns_out = ns;
    return 1;
}

int lsk_clock_gettime(int clk_id, struct timespec *tp) LSK_ASM("_clock_gettime");
int lsk_clock_gettime(int clk_id, struct timespec *tp) {
    uint64_t mach_ns;
    if (time_mach_clock_ns(clk_id, &mach_ns)) {
        if (!tp) {
            set_errno(14 /* EFAULT */);
            return -1;
        }
        tp->tv_sec = (int64_t)(mach_ns / 1000000000ULL);
        tp->tv_nsec = (int64_t)(mach_ns % 1000000000ULL);
        return 0;
    }
    int lclk = darwin_to_linux_clockid(clk_id);
    if (lclk < 0) {
        set_errno(22 /* EINVAL */);
        return -1;
    }
    long ret = time_sys_clock_gettime(lclk, tp);
    if (ret == -22 /* -EINVAL */ &&
        (lclk == LINUX_CLOCK_BOOTTIME || lclk == LINUX_CLOCK_MONOTONIC_RAW)) {
        ret = time_sys_clock_gettime(LINUX_CLOCK_MONOTONIC, tp);
    }
    if (ret < 0) {
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    return 0;
}

uint64_t lsk_clock_gettime_nsec_np(int clk_id) LSK_ASM("_clock_gettime_nsec_np");
uint64_t lsk_clock_gettime_nsec_np(int clk_id) {
    uint64_t mach_ns;
    if (time_mach_clock_ns(clk_id, &mach_ns)) return mach_ns;
    struct timespec ts;
    if (lsk_clock_gettime(clk_id, &ts) != 0) return 0;
    if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000LL) {
        set_errno(22 /* EINVAL */);
        return 0;
    }
    uint64_t sec_ns;
    if (__builtin_mul_overflow((uint64_t)ts.tv_sec, 1000000000ULL, &sec_ns)) {
        set_errno(84 /* Darwin EOVERFLOW */);
        return 0;
    }
    uint64_t total_ns;
    if (__builtin_add_overflow(sec_ns, (uint64_t)ts.tv_nsec, &total_ns)) {
        set_errno(84 /* Darwin EOVERFLOW */);
        return 0;
    }
    return total_ns;
}

static int clock_serv_to_linux_clock(uint32_t clock_serv) {
    if (clock_serv == LSK_CLOCK_PORT_CALENDAR) return LINUX_CLOCK_REALTIME;
    if (clock_serv == LSK_CLOCK_PORT_SYSTEM || clock_serv == LSK_CLOCK_PORT_LEGACY) {
        return LINUX_CLOCK_MONOTONIC;
    }
    return -1;
}

int lsk_host_get_clock_service(uint32_t host, int clock_id, uint32_t *clock_serv) LSK_ASM("_host_get_clock_service");
int lsk_host_get_clock_service(uint32_t host, int clock_id, uint32_t *clock_serv) {
    (void)host;
    if (!clock_serv) return KERN_INVALID_ARGUMENT;
    if (clock_id == DARWIN_SYSTEM_CLOCK) {
        *clock_serv = LSK_CLOCK_PORT_SYSTEM;
        return KERN_SUCCESS;
    }
    if (clock_id == DARWIN_CALENDAR_CLOCK) {
        *clock_serv = LSK_CLOCK_PORT_CALENDAR;
        return KERN_SUCCESS;
    }
    return KERN_INVALID_ARGUMENT;
}

int lsk_clock_get_time(uint32_t clock_serv, struct mach_timespec *cur_time) LSK_ASM("_clock_get_time");
int lsk_clock_get_time(uint32_t clock_serv, struct mach_timespec *cur_time) {
    if (!cur_time) return KERN_INVALID_ARGUMENT;
    int lclk = clock_serv_to_linux_clock(clock_serv);
    if (lclk < 0) return KERN_INVALID_ARGUMENT;
    struct timespec ts;
    long ret = time_sys_clock_gettime(lclk, &ts);
    if (ret < 0) return KERN_INVALID_ARGUMENT;
    cur_time->tv_sec = (uint32_t)ts.tv_sec;
    cur_time->tv_nsec = (uint32_t)ts.tv_nsec;
    return KERN_SUCCESS;
}

int lsk_clock_get_attributes(uint32_t clock_serv, int flavor, void *attr, uint32_t *cnt) LSK_ASM("_clock_get_attributes");
int lsk_clock_get_attributes(uint32_t clock_serv, int flavor, void *attr, uint32_t *cnt) {
    if (clock_serv_to_linux_clock(clock_serv) < 0) return KERN_INVALID_ARGUMENT;
    if (flavor == DARWIN_CLOCK_GET_TIME_RES) {
        if (!attr || !cnt || *cnt < 1) return KERN_INVALID_ARGUMENT;
        *(int *)attr = 1; /* 1 ns nominal resolution */
        *cnt = 1;
    }
    return KERN_SUCCESS;
}

int lsk_clock_sleep_trap(uint32_t clock_serv, int sleep_type, int sec, int nsec, struct mach_timespec *remain) LSK_ASM("_clock_sleep_trap");
int lsk_clock_sleep_trap(uint32_t clock_serv, int sleep_type, int sec, int nsec, struct mach_timespec *remain) {
    int lclk = clock_serv_to_linux_clock(clock_serv);
    if (lclk < 0) return KERN_INVALID_ARGUMENT;
    if (sec < 0 || nsec < 0 || nsec >= 1000000000) return KERN_INVALID_ARGUMENT;
    if (sleep_type != DARWIN_TIME_RELATIVE && sleep_type != DARWIN_TIME_ABSOLUTE) {
        return KERN_INVALID_ARGUMENT;
    }
    struct timespec req, rem;
    req.tv_sec = (int64_t)sec;
    req.tv_nsec = (int64_t)nsec;
    rem.tv_sec = 0;
    rem.tv_nsec = 0;
    int flags = (sleep_type == DARWIN_TIME_ABSOLUTE) ? 1 /* TIMER_ABSTIME */ : 0;
    long ret = time_sys_clock_nanosleep(lclk, flags, &req, (flags == 0 && remain) ? &rem : NULL);
    if (ret == -4 /* -EINTR */) {
        if (remain) {
            remain->tv_sec = (flags == 0 && rem.tv_sec > 0) ? (uint32_t)rem.tv_sec : 0;
            remain->tv_nsec = (flags == 0 && rem.tv_nsec > 0) ? (uint32_t)rem.tv_nsec : 0;
        }
        return KERN_ABORTED;
    }
    if (ret < 0) return KERN_INVALID_ARGUMENT;
    if (remain) {
        remain->tv_sec = 0;
        remain->tv_nsec = 0;
    }
    return KERN_SUCCESS;
}

int lsk_clock_sleep(uint32_t clock_serv, int sleep_type, int sec, int nsec, struct mach_timespec *remain) LSK_ASM("_clock_sleep");
int lsk_clock_sleep(uint32_t clock_serv, int sleep_type, int sec, int nsec, struct mach_timespec *remain) {
    return lsk_clock_sleep_trap(clock_serv, sleep_type, sec, nsec, remain);
}

int lsk_clock_alarm(uint32_t clock_serv, int alarm_type, struct mach_timespec alarm_time, uint32_t alarm_port) LSK_ASM("_clock_alarm");
int lsk_clock_alarm(uint32_t clock_serv, int alarm_type, struct mach_timespec alarm_time, uint32_t alarm_port) {
    if (clock_serv_to_linux_clock(clock_serv) < 0) return KERN_INVALID_ARGUMENT;
    if (alarm_type != DARWIN_TIME_RELATIVE && alarm_type != DARWIN_TIME_ABSOLUTE)
        return KERN_INVALID_ARGUMENT;
    if (alarm_time.tv_nsec >= 1000000000u) return KERN_INVALID_ARGUMENT;
    if (alarm_port == 0 || alarm_port == ~0u) return KERN_INVALID_ARGUMENT;
    return KERN_NOT_SUPPORTED;
}

int lsk_nanosleep(const struct timespec *req, struct timespec *rem) LSK_ASM("_nanosleep");
int lsk_nanosleep(const struct timespec *req, struct timespec *rem) {
    long ret = time_sys_nanosleep(req, rem);
    if (ret < 0) {
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    return 0;
}

int lsk_nanosleep_nocancel(const struct timespec *req, struct timespec *rem) LSK_ASM("_nanosleep$NOCANCEL");
int lsk_nanosleep_nocancel(const struct timespec *req, struct timespec *rem) {
    return lsk_nanosleep(req, rem);
}
