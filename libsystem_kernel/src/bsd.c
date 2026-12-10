#include "linux.h"
#include "lsk_klock.h"
#include "bsd_io.h"
#include "guest_signal.h"
#include "dnssd.h"
#include "errno.h"
#include "iflist.h"
#include "necp.h"
#include "net_trace.h"
#include "pathmap.h"
#include "webkit_relay_api.h"
#include "gap_log.h"
#include <stdint.h>
#include <stddef.h>
#include <stdarg.h>
#ifdef __arm64e__
#include <ptrauth.h>
#endif

typedef int64_t ssize_t;

#ifndef SYS_flock
#define SYS_flock 32
#endif
#ifndef SYS_truncate
#define SYS_truncate 45
#endif
#ifndef SYS_fallocate
#define SYS_fallocate 47
#endif
#ifndef SYS_sync
#define SYS_sync 81
#endif

struct darwin_flock {
    int64_t l_start;
    int64_t l_len;
    int32_t l_pid;
    int16_t l_type;
    int16_t l_whence;
};

struct darwin_timespec {
    int64_t tv_sec;
    long    tv_nsec;
};

struct darwin_flocktimeout {
    struct darwin_flock fl;
    struct darwin_timespec timeout;
};

struct linux_flock {
    short int l_type;
    short int l_whence;
    int32_t   _pad;
    int64_t   l_start;
    int64_t   l_len;
    int32_t   l_pid;
    int32_t   _pad2;
};

/* String comparison helper for freestanding C */
static int mystrcmp(const char *s1, const char *s2) {
    while (*s1 && (*s1 == *s2)) {
        s1++;
        s2++;
    }
    return *(const unsigned char *)s1 - *(const unsigned char *)s2;
}

static size_t mystrlen(const char *s) {
    size_t len = 0;
    if (!s) return 0;
    while (s[len]) len++;
    return len;
}

/* ---------- kqueue / kevent ---------- */

int lsk_kqueue(void) __asm__("_kqueue");
int lsk_kqueue(void) {
    long r = sys1(20 /* SYS_epoll_create1 */, 0x80000);
    if (r < 0) r = sys1(20, 0);
    if (r < 0) {
        set_errno(-(int)r);
        return -1;
    }
    lsk_sock_fd_mark_nonsock((int)r);
    return (int)r;
}

int lsk_guarded_kqueue_np(const void *guard, unsigned int guardflags) __asm__("_guarded_kqueue_np");
int lsk_guarded_kqueue_np(const void *guard, unsigned int guardflags) {
    (void)guard; (void)guardflags;
    return lsk_kqueue();
}

int lsk_kqueue_workloop_ctl(void *arg1, void *arg2, void *arg3) __asm__("___kqueue_workloop_ctl");
int lsk_kqueue_workloop_ctl(void *arg1, void *arg2, void *arg3) {
    (void)arg1; (void)arg2; (void)arg3;
    return 0;
}

int lsk_sigsuspend_nocancel(const void *sigmask) __asm__("_sigsuspend$NOCANCEL");
int lsk_sigsuspend_nocancel(const void *sigmask) {
    /* Darwin sigset_t is 4 bytes with Darwin numbering; Linux reads 8 bytes
     * (the old code passed the guest pointer through: 4 bytes of whatever
     * followed it became Linux signals 33-64, including the thread_suspend
     * park signal). Never block the synchronous faults or the park signal. */
    static const uint8_t d2l[32] = {
        0, 1, 2, 3, 4, 5, 6, 0, 8, 9, 7, 11, 31, 13, 14, 15,
        23, 19, 20, 18, 17, 21, 22, 29, 24, 25, 26, 27, 28, 0, 10, 12 };
    uint32_t d = 0;
    if (sigmask && lsk_copy_bytes(&d, sigmask, sizeof(d)) < 0) {
        set_errno(14 /* EFAULT */);
        return -1;
    }
    uint64_t l = 0;
    for (int i = 1; i < 32; i++)
        if ((d & (1u << (i - 1))) && d2l[i]) l |= 1ULL << (d2l[i] - 1);
    l &= ~((1ULL << (4 - 1)) | (1ULL << (5 - 1)) | (1ULL << (7 - 1)) | (1ULL << (8 - 1)) |
           (1ULL << (11 - 1)) | (1ULL << (31 - 1)));
    long ret = sys2(130 /* SYS_rt_sigsuspend */, (long)&l, 8);
    if (ret < 0) {
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    return 0;
}

int lsk_sigsuspend_nocancel2(const void *sigmask) __asm__("___sigsuspend_nocancel");
int lsk_sigsuspend_nocancel2(const void *sigmask) {
    return lsk_sigsuspend_nocancel(sigmask);
}

int lsk_sigsuspend(const void *sigmask) __asm__("_sigsuspend");
int lsk_sigsuspend(const void *sigmask) {
    return lsk_sigsuspend_nocancel(sigmask);
}

int lsk_sigsuspend2(const void *sigmask) __asm__("___sigsuspend");
int lsk_sigsuspend2(const void *sigmask) {
    return lsk_sigsuspend_nocancel(sigmask);
}

extern int lsk_kevent_kq(int kq, const void *changelist, int nchanges,
                         void *eventlist, int nevents, const void *timeout);
extern int lsk_kevent64_kq(int kq, const void *changelist, int nchanges,
                           void *eventlist, int nevents, unsigned int flags,
                           const void *timeout);

int lsk_kevent(int kq, const void *changelist, int nchanges,
               void *eventlist, int nevents, const void *timeout) __asm__("_kevent");
int lsk_kevent(int kq, const void *changelist, int nchanges,
               void *eventlist, int nevents, const void *timeout) {
    if (dnssd_uds_active() && nchanges >= 0 && nchanges <= 1 && nevents >= 0) {
        struct dnssd_kevent change, event;
        int64_t ts[2];
        long rc = 0;
        int claimed = 0;
        if (nchanges) rc = lsk_copy_bytes(&change, changelist, sizeof(change));
        if (!rc && timeout && nevents) rc = lsk_copy_bytes(ts, timeout, sizeof(ts));
        if (!rc) rc = dnssd_uds_kevent_ex(kq, nchanges ? &change : NULL, nevents ? &event : NULL,
                                          timeout ? ts : NULL, &claimed);
        if (claimed || rc < 0) {
            if (rc == 1 && lsk_copy_bytes(eventlist, &event, sizeof(event)) < 0) rc = -14;
            if (rc < 0) {
                set_errno(linux_to_darwin_errno(rc));
                return -1;
            }
            return (int)rc;
        }
    }
    return lsk_kevent_kq(kq, changelist, nchanges, eventlist, nevents, timeout);
}

int lsk_kevent64(int kq, const void *changelist, int nchanges,
                 void *eventlist, int nevents, unsigned int flags,
                 const void *timeout) __asm__("_kevent64");
int lsk_kevent64(int kq, const void *changelist, int nchanges,
                 void *eventlist, int nevents, unsigned int flags,
                 const void *timeout) {
    return lsk_kevent64_kq(kq, changelist, nchanges, eventlist, nevents, flags, timeout);
}

/* ---------- sysctl ---------- */

enum { D_CTL_KERN = 1, D_KERN_BOOTTIME = 21 };
extern uint64_t lsk_mach_boottime_usec(void) __asm__("_mach_boottime_usec");

static int sysctl_boottime(void *oldp, size_t *oldlenp, const void *newp) {
    struct { int64_t sec; int32_t usec, pad; } tv;
    _Static_assert(sizeof(tv) == 16, "Darwin LP64 timeval");
    if (newp) { set_errno(1); return -1; } /* EPERM: read-only */
    size_t len = sizeof(tv);
    if (oldp) {
        if (lsk_copy_bytes(&len, oldlenp, sizeof(len)) < 0) goto fault;
        if (len > sizeof(tv)) len = sizeof(tv);
        /* Loader samples CLOCK_REALTIME - CLOCK_BOOTTIME into the commpage.
         * Use the same timestamp as mach_boottime_usec on every query. */
        uint64_t us = lsk_mach_boottime_usec();
        tv.sec = (int64_t)(us / 1000000);
        tv.usec = (int32_t)(us % 1000000);
        tv.pad = 0;
        if (lsk_copy_bytes(oldp, &tv, len) < 0) goto fault;
    }
    if (oldlenp && lsk_copy_bytes(oldlenp, &len, sizeof(len)) < 0) goto fault;
    if (len < sizeof(tv)) { set_errno(12); return -1; } /* ENOMEM */
    return 0;
fault:
    set_errno(14); /* EFAULT */
    return -1;
}

static int copy_sysctl_val(void *oldp, size_t *oldlenp, const void *src, size_t src_len) {
    size_t n = src_len;
    if (oldp) {
        if (lsk_copy_bytes(&n, oldlenp, sizeof(n)) < 0) goto fault;
        if (n > src_len) n = src_len;
        if (n && lsk_copy_bytes(oldp, src, n) < 0) goto fault;
    }
    if (oldlenp && lsk_copy_bytes(oldlenp, &n, sizeof(n)) < 0) goto fault;
    if (n < src_len) { set_errno(12); return -1; }
    return 0;
fault:
    set_errno(14);
    return -1;
}

/* Selected fields of XNU's user64_extern_proc and user64_eproc. */
struct darwin_kinfo_proc {
    int64_t p_starttime_sec;   /* offset  0: kp_proc.p_un.__p_starttime.tv_sec */
    int32_t p_starttime_usec;  /* offset  8: kp_proc.p_un.__p_starttime.tv_usec */
    int32_t p_starttime_pad;   /* offset 12 */
    unsigned char prefix[16];  /* offset 16..31 */
    int32_t flag;
    int8_t stat, stat_pad[3];
    int32_t pid;
    unsigned char proc_fields[199];
    char comm[17];
    unsigned char proc_tail[36], eproc_prefix[16], pcred_prefix[80];
    uint32_t ruid, svuid, rgid, svgid;
    unsigned char pcred_tail[8];
    int32_t cred_ref;
    uint32_t uid;
    int16_t ngroups, padding;
    uint32_t groups[16];
    unsigned char vmspace_and_padding[68];
    int32_t ppid;
    unsigned char tail[84];
};
_Static_assert(sizeof(struct darwin_kinfo_proc) == 648, "Darwin arm64 kinfo_proc");
_Static_assert(offsetof(struct darwin_kinfo_proc, p_starttime_sec) == 0, "kp_proc.p_starttime.tv_sec");
_Static_assert(offsetof(struct darwin_kinfo_proc, p_starttime_usec) == 8, "kp_proc.p_starttime.tv_usec");
_Static_assert(offsetof(struct darwin_kinfo_proc, flag) == 32, "kp_proc.p_flag");
_Static_assert(offsetof(struct darwin_kinfo_proc, ppid) == 560, "eproc.e_ppid");

static int64_t g_proc_start_sec;
static int32_t g_proc_start_usec;
static volatile int g_proc_start_init;

static void bsd_get_proc_starttime(int64_t *sec_out, int32_t *usec_out) {
    if (!__atomic_load_n(&g_proc_start_init, __ATOMIC_ACQUIRE)) {
        int64_t sec = 0;
        int32_t usec = 0;
#if (defined(__aarch64__) && !defined(__linux__)) || defined(BSD_WAVE13_HOST_TEST)
        struct { int64_t tv_sec; int64_t tv_nsec; } ts = {0, 0};
        if (sys2(SYS_clock_gettime, 0 /* CLOCK_REALTIME */, (long)&ts) == 0 && ts.tv_sec > 0) {
            sec = ts.tv_sec;
            usec = (int32_t)(ts.tv_nsec / 1000);
            if (usec < 0 || usec >= 1000000) usec = 0;
        }
#endif
        if (sec <= 0) {
            uint64_t us = lsk_mach_boottime_usec();
            sec = (int64_t)(us / 1000000ULL);
            usec = (int32_t)(us % 1000000ULL);
        }
        __atomic_store_n(&g_proc_start_sec, sec, __ATOMIC_RELAXED);
        __atomic_store_n(&g_proc_start_usec, usec, __ATOMIC_RELAXED);
        __atomic_store_n(&g_proc_start_init, 1, __ATOMIC_RELEASE);
    }
    *sec_out = __atomic_load_n(&g_proc_start_sec, __ATOMIC_RELAXED);
    *usec_out = __atomic_load_n(&g_proc_start_usec, __ATOMIC_RELAXED);
}

int lsk_proc_pidpath(int, void *, uint32_t) __asm__("_proc_pidpath");
static int sysctl_proc_pid(int pid, void *oldp, size_t *oldlenp) {
    if (pid != sys0(SYS_getpid)) return copy_sysctl_val(oldp, oldlenp, NULL, 0);
    struct darwin_kinfo_proc proc = {0};
    if (oldp) {
        size_t capacity;
        if (lsk_copy_bytes(&capacity, oldlenp, sizeof(capacity)) < 0) { set_errno(14); return -1; }
        if (capacity < sizeof(proc)) {
            /* XNU copies complete process records only. */
            if (copy_sysctl_val(oldp, oldlenp, NULL, 0) < 0) return -1;
            set_errno(12);
            return -1;
        }
        bsd_get_proc_starttime(&proc.p_starttime_sec, &proc.p_starttime_usec);
        proc.pid = pid;
        proc.flag = 4; /* P_LP64 */
        proc.ppid = sys0(SYS_getppid);
        proc.stat = 2; /* SRUN */
        long rc = sys3(SYS_getresuid, &proc.ruid, &proc.uid, &proc.svuid);
        if (rc >= 0) rc = sys3(SYS_getresgid, &proc.rgid, &proc.groups[0], &proc.svgid);
        if (rc < 0) { set_errno(linux_to_darwin_errno(rc)); return -1; }
        proc.ngroups = 1;
        char path[LSK_PATH_MAX];
        if (lsk_proc_pidpath(pid, path, sizeof(path)) > 0) {
            const char *base = path;
            for (const char *p = path; *p; p++) if (*p == '/') base = p + 1;
            for (size_t i = 0; i < sizeof(proc.comm)-1 && base[i]; i++) proc.comm[i] = base[i];
        }
    }
    return copy_sysctl_val(oldp, oldlenp, &proc, sizeof(proc));
}

int lsk_proc_can_use_foreground_hw(int pid, uint32_t *reason) __asm__("_proc_can_use_foreground_hw");
int lsk_proc_can_use_foreground_hw(int pid, uint32_t *reason) {
    int error = pid <= 0 ? 22 : pid == sys0(SYS_getpid) ? 0 : 3;
    uint32_t why = error ? 99 /* PROC_FGHW_ERROR */ : 0 /* PROC_FGHW_OK */;
    if (reason) (void)lsk_copy_bytes(reason, &why, sizeof(why)); /* XNU ignores copyout errors */
    if (error) { set_errno(error); return -1; }
    return 1;
}

static int sysctl_bootuuid(void *oldp, size_t *oldlenp) {
    char uuid[37];
    long fd = sys4(SYS_openat, AT_FDCWD, "/proc/sys/kernel/random/boot_id", 0x80000, 0);
    long n = -1;
    if (fd >= 0) {
        n = sys3(SYS_read, fd, uuid, 36);
        sys1(SYS_close, fd);
    }
    if (n != 36) {
        /* procfs may be hidden in a guest root. Derive a stable identifier
         * from the same boot epoch exposed by kern.boottime. */
        const char pattern[] = "00000000-0000-4000-8000-000000000000";
        uint64_t epoch = lsk_mach_boottime_usec() / 1000000;
        for (size_t i = 0; i < 36; i++) uuid[i] = pattern[i];
        for (int i = 35; i >= 24; i--, epoch >>= 4) uuid[i] = "0123456789ABCDEF"[epoch & 15];
    }
    for (int i = 0; i < 36; i++) if (uuid[i] >= 'a' && uuid[i] <= 'f') uuid[i] -= 'a'-'A';
    uuid[36] = 0;
    return copy_sysctl_val(oldp, oldlenp, uuid, sizeof(uuid));
}

/* Linux arm64 UAPI bit indices: 0..63 = AT_HWCAP, 64..127 = AT_HWCAP2.
 * Inline names keep the freestanding table free of absolute pointers. */
static const struct { char name[28]; int bit; } arm_features[] = {
    {"arm64", -1}, {"floatingpoint", 0}, {"neon", 1}, {"AdvSIMD", 1},
    {"AdvSIMD_HPFPCvt", 1}, {"arm.AdvSIMD_HPFPCvt", 1}, {"neon_hpfp", 1}, {"neon_fp16", 10},
    {"armv8_crc32", 7}, {"armv8_1_atomics", 8}, {"armv8_2_fhm", 23},
    {"armv8_2_sha512", 21}, {"armv8_2_sha3", 17}, {"armv8_3_compnum", 14},
    {"armv8_gpi", -2}, /* PACG doesn't imply implementation-defined PAC. */
    {"arm.FEAT_AES", 3}, {"arm.FEAT_PMULL", 4}, {"arm.FEAT_SHA1", 5},
    {"arm.FEAT_SHA256", 6}, {"arm.FEAT_CRC32", 7}, {"arm.FEAT_LSE", 8},
    {"arm.FEAT_FP16", 9}, {"FEAT_FP16", 9}, {"arm.FEAT_RDM", 12},
    {"arm.FEAT_JSCVT", 13}, {"arm.FEAT_FCMA", 14}, {"arm.FEAT_LRCPC", 15},
    {"arm.FEAT_DPB", 16}, {"arm.FEAT_SHA3", 17}, {"arm.FEAT_DotProd", 20},
    {"arm.FEAT_SHA512", 21}, {"arm.FEAT_FHM", 23}, {"arm.FEAT_DIT", 24},
    {"arm.FEAT_LSE2", 25}, {"arm.FEAT_LRCPC2", 26}, {"arm.FEAT_FlagM", 27},
    {"arm.FEAT_SSBS", 28}, {"arm.FEAT_SB", 29}, {"arm.FEAT_DPB2", 64},
    {"arm.FEAT_FlagM2", 71}, {"arm.FEAT_FRINTTS", 72}, {"arm.FEAT_I8MM", 77},
    {"arm.FEAT_BF16", 78}, {"arm.FEAT_BTI", 81}, {"arm.FEAT_ECV", 83},
    {"arm.FEAT_AFP", 84}, {"arm.FEAT_RPRES", 85}, {"arm.FEAT_CSSC", 98},
    {"arm.FEAT_PAuth", 30}, {"arm.FEAT_MTE", 82}, {"arm.FEAT_MTE2", 82},
    {"arm.FEAT_WFxT", 95}, {"arm.FEAT_HBC", 108}, {"arm.FEAT_F8F32MM", 35},
    {"arm.FEAT_FP8", -3}, {"arm.FEAT_FP8DOT4", 117},
    {"arm.FEAT_SME", 87}, {"arm.FEAT_SME2", 101}, {"arm.FEAT_SME2p1", 102},
    {"arm.FEAT_SME_I16I64", 88}, {"arm.FEAT_SME_F64F64", 89},
    {"arm.FEAT_SME_B16B16", 105}, {"arm.FEAT_SME_F16F16", 106},
    {"arm.SME_I16I32", 103}, {"arm.SME_BI32I32", 104}, {"arm.FEAT_SVE_B16B16", 109},
};

static uint64_t arm_hwcap(unsigned word) {
    /* Baseline FP/AdvSIMD if procfs is hidden. Do not infer instructions
     * from the advertised Apple model. */
    static uint64_t saved[2];
    static int ready;
    if (__atomic_load_n(&ready, __ATOMIC_ACQUIRE))
        return __atomic_load_n(&saved[word], __ATOMIC_RELAXED);
    uint64_t caps[2] = {3, 0};
    long fd = sys4(SYS_openat, AT_FDCWD, "/proc/self/auxv", 0x80000, 0);
    if (fd >= 0) {
        struct { uint64_t key, value; } entries[64];
        long n = sys3(SYS_read, fd, entries, sizeof(entries));
        sys1(SYS_close, fd);
        int have_caps = 0, complete = 0;
        for (long i = 0; i < n / (long)sizeof(entries[0]); i++) {
            if (entries[i].key == 0) { complete = 1; break; }
            if (entries[i].key == 16) { caps[0] = entries[i].value; have_caps = 1; }
            if (entries[i].key == 26) caps[1] = entries[i].value;
        }
        if (have_caps && complete) {
            __atomic_store_n(&saved[0], caps[0], __ATOMIC_RELAXED);
            __atomic_store_n(&saved[1], caps[1], __ATOMIC_RELAXED);
            __atomic_store_n(&ready, 1, __ATOMIC_RELEASE);
        }
    }
    return caps[word];
}

static int arm_feature_value(int bit) {
    if (bit == -3) {
        /* ACLE FEAT_FP8 needs F8CVT and both E4M3 and E5M2 formats. */
        uint64_t mask = (1ULL << 51) | (1ULL << 55) | (1ULL << 56);
        return (arm_hwcap(1) & mask) == mask;
    }
    if (bit < 0) return bit == -1;
    return (arm_hwcap(bit / 64) >> (bit % 64)) & 1;
}

static uint64_t tbfrequency(void) {
#ifdef __aarch64__
    uint64_t freq;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
    return freq;
#else
    return 0; /* Host harness lacks the architectural counter. */
#endif
}

int lsk_sysctlbyname(const char *name, size_t namelen, void *oldp, size_t *oldlenp, void *newp, size_t newlen) __asm__("___sysctlbyname");
int lsk_sysctlbyname(const char *name, size_t namelen, void *oldp, size_t *oldlenp, void *newp, size_t newlen) {
    if (!name) {
        set_errno(22); /* EINVAL */
        return -1;
    }

    /* The raw __sysctlbyname entry takes a byte count without a NUL.
     * Our private name-to-OID dispatch passes a C string and zero length. */
    char key[128];
    if (namelen) {
        if (namelen >= sizeof(key)) { set_errno(63); return -1; } /* ENAMETOOLONG */
        if (lsk_copy_bytes(key, name, namelen) < 0) { set_errno(14); return -1; }
        key[namelen] = '\0';
        name = key;
    }
    if (mystrcmp(name, "kern.boottime") == 0) return sysctl_boottime(oldp, oldlenp, newp);
    if (mystrcmp(name, WEBKIT_RELAY_CTL) == 0) {
        int error = webkit_relay_control(oldp, oldlenp, newp, newlen);
        if (error) { set_errno(error); return -1; }
        return 0;
    }
    if (newp) { set_errno(1); return -1; } /* remaining entries are read-only */
    if (!mystrcmp(name, "kern.osproductversion") || !mystrcmp(name, "kern.iossupportversion"))
        return copy_sysctl_val(oldp, oldlenp, "26.6.2", sizeof("26.6.2"));
    if (!mystrcmp(name, "kern.bootsessionuuid")) return sysctl_bootuuid(oldp, oldlenp);
    if (!mystrcmp(name, "machdep.cpu.brand_string"))
        return copy_sysctl_val(oldp, oldlenp, "Apple A18", sizeof("Apple A18"));
    if (!mystrcmp(name, "hw.cpufamily")) {
        uint32_t family = 0x204526d0; /* A18 Tupai (iPhone17,3), not A12 Vortex */
        return copy_sysctl_val(oldp, oldlenp, &family, sizeof(family));
    }
    if (!mystrcmp(name, "hw.tbfrequency")) {
        uint64_t hz = tbfrequency();
        return copy_sysctl_val(oldp, oldlenp, &hz, sizeof(hz));
    }
    size_t prefix = 0;
    while (prefix < 12 && name[prefix] == "hw.optional."[prefix]) prefix++;
    if (prefix == 12) {
        for (size_t i = 0; i < sizeof(arm_features)/sizeof(arm_features[0]); i++) {
            if (!mystrcmp(name + 12, arm_features[i].name)) {
                int value = arm_feature_value(arm_features[i].bit);
                return copy_sysctl_val(oldp, oldlenp, &value, sizeof(value));
            }
        }
    }
    if (mystrcmp(name, "hw.ncpu") == 0 ||
        mystrcmp(name, "hw.activecpu") == 0 ||
        mystrcmp(name, "hw.physicalcpu") == 0 ||
        mystrcmp(name, "hw.physicalcpu_max") == 0 ||
        mystrcmp(name, "hw.logicalcpu") == 0 ||
        mystrcmp(name, "hw.logicalcpu_max") == 0) {
        int ncpu = 8;
        return copy_sysctl_val(oldp, oldlenp, &ncpu, sizeof(ncpu));
    }
    if (mystrcmp(name, "hw.pagesize") == 0) {
        int pagesize = 16384;
        return copy_sysctl_val(oldp, oldlenp, &pagesize, sizeof(pagesize));
    }
    if (mystrcmp(name, "hw.memsize") == 0) {
        uint64_t mem = 8ULL * 1024 * 1024 * 1024;
        return copy_sysctl_val(oldp, oldlenp, &mem, sizeof(mem));
    }
    if (mystrcmp(name, "hw.machine") == 0) {
        static const char mach[] = "iPhone17,3";
        return copy_sysctl_val(oldp, oldlenp, mach, sizeof(mach));
    }
    if (mystrcmp(name, "hw.model") == 0) {
        static const char model[] = "D47AP";
        return copy_sysctl_val(oldp, oldlenp, model, sizeof(model));
    }
    if (mystrcmp(name, "kern.ostype") == 0) {
        static const char ostype[] = "Darwin";
        return copy_sysctl_val(oldp, oldlenp, ostype, sizeof(ostype));
    }
    if (mystrcmp(name, "hw.targettype") == 0) {
        static const char tt[] = "D47";
        return copy_sysctl_val(oldp, oldlenp, tt, sizeof(tt));
    }
    /* iOS 26 identity aliases of hw.machine / hw.model. */
    if (!mystrcmp(name, "hw.product")) return copy_sysctl_val(oldp, oldlenp, "iPhone17,3", sizeof("iPhone17,3"));
    if (!mystrcmp(name, "hw.target")) return copy_sysctl_val(oldp, oldlenp, "D47AP", sizeof("D47AP"));
    /* Integer state a customer iPhone reports as 0: not a VM guest, Lockdown
     * Mode off, no ephemeral (shared iPad) storage, no Security Research
     * Device, no pending shutdown or userspace reboot. Probed at launch by
     * libsystem, WebKit and analytics SDKs in every app. */
    if (!mystrcmp(name, "kern.hv_vmm_present") || !mystrcmp(name, "security.mac.lockdown_mode_state") ||
        !mystrcmp(name, "hw.ephemeral_storage") || !mystrcmp(name, "hw.features.allows_security_research") ||
        !mystrcmp(name, "kern.willshutdown") || !mystrcmp(name, "kern.willuserspacereboot")) {
        int zero = 0;
        return copy_sysctl_val(oldp, oldlenp, &zero, sizeof(zero));
    }
    if (mystrcmp(name, "hw.cputype") == 0) {
        int cputype = 0x0100000c; /* CPU_TYPE_ARM64 */
        return copy_sysctl_val(oldp, oldlenp, &cputype, sizeof(cputype));
    }
    if (mystrcmp(name, "hw.cpusubtype") == 0) {
        int subtype = 2; /* CPU_SUBTYPE_ARM64E */
        return copy_sysctl_val(oldp, oldlenp, &subtype, sizeof(subtype));
    }
    if (mystrcmp(name, "hw.byteorder") == 0) {
        int bo = 1234;
        return copy_sysctl_val(oldp, oldlenp, &bo, sizeof(bo));
    }
    if (mystrcmp(name, "kern.osrelease") == 0) {
        static const char rel[] = "23.6.0";
        return copy_sysctl_val(oldp, oldlenp, rel, sizeof(rel));
    }
    if (mystrcmp(name, "kern.osversion") == 0) {
        static const char ver[] = "23G90";
        return copy_sysctl_val(oldp, oldlenp, ver, sizeof(ver));
    }
    if (mystrcmp(name, "kern.version") == 0) {
        static const char kver[] = "Darwin Kernel Version 23.6.0";
        return copy_sysctl_val(oldp, oldlenp, kver, sizeof(kver));
    }
    if (mystrcmp(name, "kern.hostname") == 0) {
        static const char host[] = "localhost";
        return copy_sysctl_val(oldp, oldlenp, host, sizeof(host));
    }
    if (mystrcmp(name, "kern.saved_ids") == 0) {
        int saved = 1;
        return copy_sysctl_val(oldp, oldlenp, &saved, sizeof(saved));
    }
    if (mystrcmp(name, "kern.usrstack64") == 0) {
        uint64_t stk = 0x7000000000ULL;
        return copy_sysctl_val(oldp, oldlenp, &stk, sizeof(stk));
    }
    if (mystrcmp(name, "kern.wq_limit_cooperative_threads") == 0) {
        int limit = 16;
        return copy_sysctl_val(oldp, oldlenp, &limit, sizeof(limit));
    }
    if (mystrcmp(name, "hw.cachelinesize") == 0) {
        int cls = 64;
        return copy_sysctl_val(oldp, oldlenp, &cls, sizeof(cls));
    }
    if (mystrcmp(name, "hw.l2cachesize") == 0) {
        int l2 = 4 * 1024 * 1024;
        return copy_sysctl_val(oldp, oldlenp, &l2, sizeof(l2));
    }
    if (mystrcmp(name, "hw.nperflevels") == 0) {
        int levels = 2;
        return copy_sysctl_val(oldp, oldlenp, &levels, sizeof(levels));
    }
    /* SD 8 Gen 1: perflevel0 = X2 + 3x A710, perflevel1 = 4x A510. */
    if (mystrcmp(name, "hw.perflevel0.physicalcpu_max") == 0 ||
        mystrcmp(name, "hw.perflevel0.physicalcpu") == 0 ||
        mystrcmp(name, "hw.perflevel0.logicalcpu_max") == 0 ||
        mystrcmp(name, "hw.perflevel0.logicalcpu") == 0 ||
        mystrcmp(name, "hw.perflevel1.physicalcpu_max") == 0 ||
        mystrcmp(name, "hw.perflevel1.physicalcpu") == 0 ||
        mystrcmp(name, "hw.perflevel1.logicalcpu_max") == 0 ||
        mystrcmp(name, "hw.perflevel1.logicalcpu") == 0) {
        int cpu = 4;
        return copy_sysctl_val(oldp, oldlenp, &cpu, sizeof(cpu));
    }
    if (mystrcmp(name, "kern.memorystatus_vm_pressure_level") == 0) {
        int press = 0;
        return copy_sysctl_val(oldp, oldlenp, &press, sizeof(press));
    }
    if (mystrcmp(name, "kern.bootargs") == 0) {
        static const char args[] = "";
        return copy_sysctl_val(oldp, oldlenp, args, sizeof(args));
    }

    {
        char gname[160] = "sysctl.";
        size_t gl = 7;
        for (size_t i = 0; name[i] && gl + 1 < sizeof(gname); i++) gname[gl++] = name[i];
        gname[gl] = '\0';
        iosw_gap("syscall", gname, NULL, IOSW_GAP_CALLER());
    }
    set_errno(2); /* ENOENT */
    return -1;
}

static char g_sysctl_names[128][64];
static int g_num_sysctl_names = 0;
static unsigned char g_sysctl_names_lock;

static int sysctl_name_to_oid(const char *name) {
    lsk_kenter();
    while (__atomic_test_and_set(&g_sysctl_names_lock, __ATOMIC_ACQUIRE)) {}
    int count = __atomic_load_n(&g_num_sysctl_names, __ATOMIC_RELAXED);
    int i = 0;
    while (i < count && mystrcmp(g_sysctl_names[i], name)) i++;
    if (i == count) {
        size_t len = mystrlen(name);
        if (i < (int)(sizeof(g_sysctl_names)/sizeof(g_sysctl_names[0])) && len < sizeof(g_sysctl_names[0])) {
            for (size_t j = 0; j <= len; j++) g_sysctl_names[i][j] = name[j];
            __atomic_store_n(&g_num_sysctl_names, i + 1, __ATOMIC_RELEASE);
        } else i = -2;
    }
    __atomic_clear(&g_sysctl_names_lock, __ATOMIC_RELEASE);
    lsk_kexit();
    return i + 1;
}

int lsk_sysctl(int *name, uint32_t namelen, void *oldp, size_t *oldlenp, void *newp, size_t newlen) __asm__("___sysctl");
int lsk_sysctl(int *name, uint32_t namelen, void *oldp, size_t *oldlenp, void *newp, size_t newlen) {
    int mib[12]; /* CTL_MAXNAME */
    if (!name || namelen < 2 || namelen > 12) {
        set_errno(22); /* EINVAL */
        return -1;
    }

    if (lsk_copy_bytes(mib, name, namelen * sizeof(int)) < 0) { set_errno(14); return -1; }
    name = mib;
    int top = name[0];
    int sub = name[1];

    if (top == D_CTL_KERN && sub == 14 /* KERN_PROC */) {
        if (namelen != 4) { set_errno(22); return -1; }
        if (name[2] != 1 /* KERN_PROC_PID */) { set_errno(2); return -1; }
        if (newp) { set_errno(1); return -1; }
        return sysctl_proc_pid(name[3], oldp, oldlenp);
    }

    if (top == 4 /* CTL_NET */) {
        int r = lsk_net_sysctl(name, namelen, oldp, oldlenp, newp, newlen);
        if (r < 0) {
            set_errno(linux_to_darwin_errno(r));
            return -1;
        }
        return 0;
    }

    if (top == 0 /* CTL_SYSCTL */ && sub == 3 /* CTL_SYSCTL_NAME2OID */) {
        if (!newp || newlen == 0) {
            set_errno(22); /* EINVAL */
            return -1;
        }
        char sname[128];
        size_t slen = newlen < sizeof(sname) - 1 ? newlen : sizeof(sname) - 1;
        if (lsk_copy_bytes(sname, newp, slen) < 0) { set_errno(14); return -1; }
        sname[slen] = '\0';
        while (slen > 0 && sname[slen - 1] == '\0') {
            slen--;
            sname[slen] = '\0';
        }

        if (mystrcmp(sname, "kern.boottime") == 0) {
            const int oid[] = { D_CTL_KERN, D_KERN_BOOTTIME };
            return copy_sysctl_val(oldp, oldlenp, oid, sizeof(oid));
        }
        size_t test_len = 0;
        int check = lsk_sysctlbyname(sname, slen, NULL, &test_len, NULL, 0);
        if (check != 0) {
            set_errno(2); /* ENOENT */
            return -1;
        }

        int id = sysctl_name_to_oid(sname);
        if (id < 0) {
            set_errno(2); /* ENOENT */
            return -1;
        }
        int oid[2] = { 1000, id };
        return copy_sysctl_val(oldp, oldlenp, oid, sizeof(oid));
    }

    if (top == 1000) {
        if (sub > 0 && sub <= __atomic_load_n(&g_num_sysctl_names, __ATOMIC_ACQUIRE)) {
            return lsk_sysctlbyname(g_sysctl_names[sub-1], 0, oldp, oldlenp, newp, newlen);
        }
        set_errno(2); /* ENOENT */
        return -1;
    }

    if (top == 6 /* CTL_HW */) {
        if (sub == 3 /* HW_NCPU */ || sub == 25 /* HW_AVAILCPU */) {
            int ncpu = 8;
            return copy_sysctl_val(oldp, oldlenp, &ncpu, sizeof(ncpu));
        }
        if (sub == 7 /* HW_PAGESIZE */) {
            int pagesize = 16384;
            return copy_sysctl_val(oldp, oldlenp, &pagesize, sizeof(pagesize));
        }
        if (sub == 24 /* HW_MEMSIZE */) {
            uint64_t mem = 8ULL * 1024 * 1024 * 1024;
            return copy_sysctl_val(oldp, oldlenp, &mem, sizeof(mem));
        }
        if (sub == 4 /* HW_BYTEORDER */) {
            int bo = 1234;
            return copy_sysctl_val(oldp, oldlenp, &bo, sizeof(bo));
        }
        if (sub == 1 /* HW_MACHINE */) {
            static const char mach[] = "iPhone17,3";
            return copy_sysctl_val(oldp, oldlenp, mach, sizeof(mach));
        }
        if (sub == 2 /* HW_MODEL */) {
            static const char model[] = "D47AP";
            return copy_sysctl_val(oldp, oldlenp, model, sizeof(model));
        }
    } else if (top == D_CTL_KERN) {
        if (sub == D_KERN_BOOTTIME) {
            if (namelen != 2) { set_errno(20); return -1; } /* ENOTDIR */
            return sysctl_boottime(oldp, oldlenp, newp);
        }
        /* Libc uname() fails as a whole when KERN_OSTYPE is missing. */
        if (sub == 1 /* KERN_OSTYPE */) {
            static const char ostype[] = "Darwin";
            return copy_sysctl_val(oldp, oldlenp, ostype, sizeof(ostype));
        }
        if (sub == 2 /* KERN_OSRELEASE */) {
            static const char rel[] = "23.6.0";
            return copy_sysctl_val(oldp, oldlenp, rel, sizeof(rel));
        }
        if (sub == 4 /* KERN_VERSION */) {
            static const char kver[] = "Darwin Kernel Version 23.6.0";
            return copy_sysctl_val(oldp, oldlenp, kver, sizeof(kver));
        }
        if (sub == 10 /* KERN_HOSTNAME */) {
            static const char host[] = "localhost";
            return copy_sysctl_val(oldp, oldlenp, host, sizeof(host));
        }
        if (sub == 65 /* KERN_OSVERSION */) {
            static const char ver[] = "23G90";
            return copy_sysctl_val(oldp, oldlenp, ver, sizeof(ver));
        }
    }

    {
        /* Unknown MIB: name the numeric OID path (sysctl.mib.1.59.3). */
        char gname[96] = "sysctl.mib";
        size_t gl = 10;
        for (uint32_t i = 0; i < namelen && gl + 14 < sizeof(gname); i++) {
            char part[16];
            const char *p = iosw_gap_snum(part, sizeof(part), ".", name[i]);
            while (*p) gname[gl++] = *p++;
        }
        gname[gl] = '\0';
        iosw_gap("syscall", gname, NULL, IOSW_GAP_CALLER());
    }
    set_errno(2); /* ENOENT */
    return -1;
}

/* ---------- I/O (write, read, open, close, etc.) ---------- */

ssize_t lsk_write(int fd, const void *buf, size_t count) __asm__("_write");
ssize_t lsk_write(int fd, const void *buf, size_t count) {
    long ret = lsk_socket_write(fd, buf, count, 0);
    if (ret < 0) {
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    return ret;
}

ssize_t lsk_write_nocancel(int fd, const void *buf, size_t count) __asm__("_write$NOCANCEL");
ssize_t lsk_write_nocancel(int fd, const void *buf, size_t count) {
    return lsk_write(fd, buf, count);
}
ssize_t lsk_write_nocancel_m(int fd, const void *buf, size_t count) __asm__("___write_nocancel");
ssize_t lsk_write_nocancel_m(int fd, const void *buf, size_t count) {
    return lsk_write(fd, buf, count);
}

ssize_t lsk_writev(int fd, const void *iov, int iovcnt) __asm__("_writev");
ssize_t lsk_writev(int fd, const void *iov, int iovcnt) {
    long ret = lsk_socket_write(fd, iov, (size_t)iovcnt, 1);
    if (ret < 0) {
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    return ret;
}

ssize_t lsk_writev_nocancel(int fd, const void *iov, int iovcnt) __asm__("_writev$NOCANCEL");
ssize_t lsk_writev_nocancel(int fd, const void *iov, int iovcnt) {
    return lsk_writev(fd, iov, iovcnt);
}
ssize_t lsk_writev_nocancel_m(int fd, const void *iov, int iovcnt) __asm__("___writev_nocancel");
ssize_t lsk_writev_nocancel_m(int fd, const void *iov, int iovcnt) {
    return lsk_writev(fd, iov, iovcnt);
}

ssize_t lsk_pwrite(int fd, const void *buf, size_t count, int64_t offset) __asm__("_pwrite");
ssize_t lsk_pwrite(int fd, const void *buf, size_t count, int64_t offset) {
    long ret = sys4(SYS_pwrite64, fd, (long)buf, count, offset);
    if (ret < 0) {
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    return ret;
}

ssize_t lsk_pwrite_nocancel(int fd, const void *buf, size_t count, int64_t offset) __asm__("_pwrite$NOCANCEL");
ssize_t lsk_pwrite_nocancel(int fd, const void *buf, size_t count, int64_t offset) {
    return lsk_pwrite(fd, buf, count, offset);
}
ssize_t lsk_pwrite_nocancel_m(int fd, const void *buf, size_t count, int64_t offset) __asm__("___pwrite_nocancel");
ssize_t lsk_pwrite_nocancel_m(int fd, const void *buf, size_t count, int64_t offset) {
    return lsk_pwrite(fd, buf, count, offset);
}

long lsk_kevent_owed_recv_error(int fd, long ret); /* kevent.c */
ssize_t lsk_read(int fd, void *buf, size_t count) __asm__("_read");
ssize_t lsk_read(int fd, void *buf, size_t count) {
    long ret = sys3(SYS_read, fd, (long)buf, count);
    if (count) ret = lsk_kevent_owed_recv_error(fd, ret);
    if (nt_on() && count) nt_io(fd, 0, ret, 0, 0);
    if (ret < 0) {
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    return ret;
}

ssize_t lsk_read_nocancel(int fd, void *buf, size_t count) __asm__("_read$NOCANCEL");
ssize_t lsk_read_nocancel(int fd, void *buf, size_t count) {
    return lsk_read(fd, buf, count);
}
ssize_t lsk_read_nocancel_m(int fd, void *buf, size_t count) __asm__("___read_nocancel");
ssize_t lsk_read_nocancel_m(int fd, void *buf, size_t count) {
    return lsk_read(fd, buf, count);
}

ssize_t lsk_readv(int fd, const void *iov, int iovcnt) __asm__("_readv");
ssize_t lsk_readv(int fd, const void *iov, int iovcnt) {
    long ret = sys3(SYS_readv, fd, (long)iov, iovcnt);
    if (iovcnt > 0) ret = lsk_kevent_owed_recv_error(fd, ret);
    if (nt_on() && iovcnt > 0) nt_io(fd, 0, ret, 0, 0);
    if (ret < 0) {
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    return ret;
}

ssize_t lsk_readv_nocancel(int fd, const void *iov, int iovcnt) __asm__("_readv$NOCANCEL");
ssize_t lsk_readv_nocancel(int fd, const void *iov, int iovcnt) {
    return lsk_readv(fd, iov, iovcnt);
}
ssize_t lsk_readv_nocancel_m(int fd, const void *iov, int iovcnt) __asm__("___readv_nocancel");
ssize_t lsk_readv_nocancel_m(int fd, const void *iov, int iovcnt) {
    return lsk_readv(fd, iov, iovcnt);
}

ssize_t lsk_pread(int fd, void *buf, size_t count, int64_t offset) __asm__("_pread");
ssize_t lsk_pread(int fd, void *buf, size_t count, int64_t offset) {
    long ret = sys4(SYS_pread64, fd, (long)buf, count, offset);
    if (ret < 0) {
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    return ret;
}

ssize_t lsk_pread_nocancel(int fd, void *buf, size_t count, int64_t offset) __asm__("_pread$NOCANCEL");
ssize_t lsk_pread_nocancel(int fd, void *buf, size_t count, int64_t offset) {
    return lsk_pread(fd, buf, count, offset);
}
ssize_t lsk_pread_nocancel_m(int fd, void *buf, size_t count, int64_t offset) __asm__("___pread_nocancel");
ssize_t lsk_pread_nocancel_m(int fd, void *buf, size_t count, int64_t offset) {
    return lsk_pread(fd, buf, count, offset);
}

#define DARWIN_AT_FDCWD            (-2)
#define DARWIN_AT_SYMLINK_NOFOLLOW 0x0020
#define DARWIN_AT_SYMLINK_FOLLOW   0x0040
#define DARWIN_AT_REMOVEDIR        0x0080

static inline int translate_at_fd(int fd) {
    if (fd == DARWIN_AT_FDCWD) return AT_FDCWD;
    return fd == AT_FDCWD ? -1 : fd;
}

static inline int translate_at_flags(int darwin_flags) {
    int lflags = 0;
    if (darwin_flags & DARWIN_AT_SYMLINK_NOFOLLOW)
        lflags |= 0x100; /* Linux AT_SYMLINK_NOFOLLOW */
    if (darwin_flags & DARWIN_AT_REMOVEDIR)
        lflags |= 0x200; /* Linux AT_REMOVEDIR */
    if (darwin_flags & DARWIN_AT_SYMLINK_FOLLOW)
        lflags |= 0x400; /* Linux AT_SYMLINK_FOLLOW */
    return lflags;
}

extern long lsk_copy_path(char *, const char *, size_t);

/* pathmap only maps existing entries. For a new leaf (including a dangling
 * symlink target), map its parent with the trailing slash so pathmap checks
 * that the parent is safe to follow. Never reinterpret relative link text. */
static const char *map_link_path(char *path, char mapped[LSK_PATH_MAX], int target) {
    if (path[0] != '/') return path;
    const char *existing = lsk_path_remap(path, mapped, LSK_PATH_MAX);
    if (existing != path) return existing;
    char *leaf = path + mystrlen(path);
    while (leaf > path && leaf[-1] != '/') leaf--;
    if (!*leaf || leaf == path + 1 || !mystrcmp(leaf, ".") || !mystrcmp(leaf, "..")) return path;
    char first = *leaf;
    *leaf = 0;
    const char *parent = lsk_path_remap(path, mapped, LSK_PATH_MAX);
    *leaf = first;
    if (parent == path) return path;
    size_t n = mystrlen(mapped), len = mystrlen(leaf);
    if (mapped[n-1] != '/') mapped[n++] = '/';
    if (n + len >= LSK_PATH_MAX) return NULL;
    for (size_t i = 0; i <= len; i++) mapped[n+i] = leaf[i];
    /* A whole-path miss can also mean pathmap rejected an existing unsafe
     * symlink. Don't turn that rejection into a mapped symlink target. */
    char byte;
    if (target && sys4(SYS_readlinkat, AT_FDCWD, mapped, &byte, 1) >= 0) return path;
    return mapped;
}

static int create_link(int fromfd, const char *from, int tofd, const char *to,
                       int flags, int symbolic) {
    char a[LSK_PATH_MAX], b[LSK_PATH_MAX], ma[LSK_PATH_MAX], mb[LSK_PATH_MAX];
    long ret = lsk_copy_path(a, from, sizeof(a));
    if (!ret) ret = lsk_copy_path(b, to, sizeof(b));
    if (!ret) {
        if (a[0] == '/') fromfd = DARWIN_AT_FDCWD;
        if (b[0] == '/') tofd = DARWIN_AT_FDCWD;
        from = symbolic ? map_link_path(a, ma, 1) : lsk_path_remap(a, ma, sizeof(ma));
        to = map_link_path(b, mb, 0);
        if (symbolic && from == ma && ma[0] != '/') {
            /* A relative sysroot is based at cwd; symlink contents would
             * otherwise be resolved relative to the link's parent. */
            long cwd = sys2(SYS_getcwd, a, sizeof(a)); /* includes terminator */
            size_t len = mystrlen(ma);
            if (cwd < 0) ret = cwd;
            else if ((size_t)cwd + len >= sizeof(a)) ret = -36;
            else {
                a[cwd-1] = '/';
                for (size_t i = 0; i <= len; i++) a[cwd+i] = ma[i];
                from = a;
            }
        }
        if (ret < 0) { set_errno(linux_to_darwin_errno(ret)); return -1; }
        if (!from || !to) ret = -36;
        else if (symbolic) ret = sys3(SYS_symlinkat, from, translate_at_fd(tofd), to);
        else ret = sys5(SYS_linkat, translate_at_fd(fromfd), from, translate_at_fd(tofd), to, flags);
    }
    if (ret < 0) { set_errno(linux_to_darwin_errno(ret)); return -1; }
    return 0;
}

int lsk_symlinkat(const char *target, int fd, const char *path) __asm__("_symlinkat");
int lsk_symlinkat(const char *target, int fd, const char *path) {
    return create_link(0, target, fd, path, 0, 1);
}
int lsk_symlink(const char *target, const char *path) __asm__("_symlink");
int lsk_symlink(const char *target, const char *path) {
    return lsk_symlinkat(target, DARWIN_AT_FDCWD, path);
}
int lsk_linkat(int fromfd, const char *from, int tofd, const char *to, int flags) __asm__("_linkat");
int lsk_linkat(int fromfd, const char *from, int tofd, const char *to, int flags) {
    if (flags & ~DARWIN_AT_SYMLINK_FOLLOW) { set_errno(22); return -1; }
    return create_link(fromfd, from, tofd, to, translate_at_flags(flags), 0);
}
int lsk_link(const char *from, const char *to) __asm__("_link");
int lsk_link(const char *from, const char *to) {
    return lsk_linkat(DARWIN_AT_FDCWD, from, DARWIN_AT_FDCWD, to, DARWIN_AT_SYMLINK_FOLLOW);
}

static int darwin_open_flags_to_linux(int flags) {
    int lflags = 0;
    if ((flags & 3) == 0) lflags |= 00;      /* O_RDONLY */
    else if ((flags & 3) == 1) lflags |= 01; /* O_WRONLY */
    else if ((flags & 3) == 2) lflags |= 02; /* O_RDWR */
    if (flags & 0x0004) lflags |= 04000;    /* O_NONBLOCK */
    if (flags & 0x0008) lflags |= 02000;    /* O_APPEND */
    if (flags & 0x0040) lflags |= 020000;   /* O_ASYNC */
    if (flags & 0x0080) lflags |= 04010000; /* O_FSYNC / O_SYNC */
    if (flags & 0x0100) lflags |= 0100000;  /* O_NOFOLLOW (arm64) */
    if (flags & 0x0200) lflags |= 0100;     /* O_CREAT */
    if (flags & 0x0400) lflags |= 01000;    /* O_TRUNC */
    if (flags & 0x0800) lflags |= 0200;     /* O_EXCL */
    if (flags & 0x20000) lflags |= 0400;    /* O_NOCTTY */
    if (flags & 0x100000) lflags |= 040000; /* O_DIRECTORY (arm64; 0200000 is O_DIRECT here) */
    if (flags & 0x1000000) lflags |= 02000000;/* O_CLOEXEC */
    return lflags;
}

static int internal_openat(int dirfd, const char *path, int flags, int mode) {
    char rbuf[LSK_PATH_MAX];
    path = lsk_path_remap(path, rbuf, sizeof(rbuf));
    if ((flags & 0x0200 /* O_CREAT */) && mode == 0) {
        mode = 0666;
    }
    int lflags = darwin_open_flags_to_linux(flags);
    long ret = sys4(SYS_openat, dirfd, (long)path, lflags, mode);
    if (ret < 0) {
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    if (flags & 0x0030 /* O_SHLOCK | O_EXLOCK */) {
        /* XNU takes the flock as part of open: with O_NONBLOCK a held lock
         * fails the open with EAGAIN, and any lock failure fails the open. */
        int op = (flags & 0x0020) ? 2 /* LOCK_EX */ : 1 /* LOCK_SH */;
        if (flags & 0x0004 /* O_NONBLOCK */) op |= 4 /* LOCK_NB */;
        long lr;
        do lr = sys2(SYS_flock, ret, op); while (lr == -4 /* EINTR */);
        if (lr < 0) {
            sys1(SYS_close, ret);
            set_errno(linux_to_darwin_errno(lr));
            return -1;
        }
    }
    lsk_sock_fd_mark_nonsock((int)ret);
    return (int)ret;
}

int lsk_open(const char *path, int flags, ...) __asm__("_open");
int lsk_open(const char *path, int flags, ...) {
    register long reg_x2 __asm__("x2");
    long captured_x2 = reg_x2;
    int mode = 0;
    if (flags & 0x0200 /* O_CREAT */) {
        va_list ap;
        va_start(ap, flags);
        mode = va_arg(ap, int);
        va_end(ap);
        if (mode == 0 && captured_x2 != 0) {
            mode = (int)captured_x2;
        }
    }
    return internal_openat(AT_FDCWD, path, flags, mode);
}
int lsk_open_m(const char *path, int flags, ...) __asm__("___open");
int lsk_open_m(const char *path, int flags, ...) {
    register long reg_x2 __asm__("x2");
    long captured_x2 = reg_x2;
    int mode = 0;
    if (flags & 0x0200 /* O_CREAT */) {
        va_list ap;
        va_start(ap, flags);
        mode = va_arg(ap, int);
        va_end(ap);
        if (mode == 0 && captured_x2 != 0) {
            mode = (int)captured_x2;
        }
    }
    return internal_openat(AT_FDCWD, path, flags, mode);
}

int lsk_open_nocancel(const char *path, int flags, ...) __asm__("_open$NOCANCEL");
int lsk_open_nocancel(const char *path, int flags, ...) {
    register long reg_x2 __asm__("x2");
    long captured_x2 = reg_x2;
    int mode = 0;
    if (flags & 0x0200) {
        va_list ap;
        va_start(ap, flags);
        mode = va_arg(ap, int);
        va_end(ap);
        if (mode == 0 && captured_x2 != 0) mode = (int)captured_x2;
    }
    return internal_openat(AT_FDCWD, path, flags, mode);
}
int lsk_open_nocancel_m(const char *path, int flags, ...) __asm__("___open_nocancel");
int lsk_open_nocancel_m(const char *path, int flags, ...) {
    register long reg_x2 __asm__("x2");
    long captured_x2 = reg_x2;
    int mode = 0;
    if (flags & 0x0200) {
        va_list ap;
        va_start(ap, flags);
        mode = va_arg(ap, int);
        va_end(ap);
        if (mode == 0 && captured_x2 != 0) mode = (int)captured_x2;
    }
    return internal_openat(AT_FDCWD, path, flags, mode);
}

int lsk_openat(int fd, const char *path, int flags, ...) __asm__("_openat");
int lsk_openat(int fd, const char *path, int flags, ...) {
    register long reg_x3 __asm__("x3");
    long captured_x3 = reg_x3;
    int mode = 0;
    if (flags & 0x0200) {
        va_list ap;
        va_start(ap, flags);
        mode = va_arg(ap, int);
        va_end(ap);
        if (mode == 0 && captured_x3 != 0) mode = (int)captured_x3;
    }
    return internal_openat(translate_at_fd(fd), path, flags, mode);
}
int lsk_openat_m(int fd, const char *path, int flags, ...) __asm__("___openat");
int lsk_openat_m(int fd, const char *path, int flags, ...) {
    register long reg_x3 __asm__("x3");
    long captured_x3 = reg_x3;
    int mode = 0;
    if (flags & 0x0200) {
        va_list ap;
        va_start(ap, flags);
        mode = va_arg(ap, int);
        va_end(ap);
        if (mode == 0 && captured_x3 != 0) mode = (int)captured_x3;
    }
    return internal_openat(translate_at_fd(fd), path, flags, mode);
}

int lsk_openat_nocancel(int fd, const char *path, int flags, ...) __asm__("_openat$NOCANCEL");
int lsk_openat_nocancel(int fd, const char *path, int flags, ...) {
    register long reg_x3 __asm__("x3");
    long captured_x3 = reg_x3;
    int mode = 0;
    if (flags & 0x0200) {
        va_list ap;
        va_start(ap, flags);
        mode = va_arg(ap, int);
        va_end(ap);
        if (mode == 0 && captured_x3 != 0) mode = (int)captured_x3;
    }
    return internal_openat(translate_at_fd(fd), path, flags, mode);
}
int lsk_openat_nocancel_m(int fd, const char *path, int flags, ...) __asm__("___openat_nocancel");
int lsk_openat_nocancel_m(int fd, const char *path, int flags, ...) {
    register long reg_x3 __asm__("x3");
    long captured_x3 = reg_x3;
    int mode = 0;
    if (flags & 0x0200) {
        va_list ap;
        va_start(ap, flags);
        mode = va_arg(ap, int);
        va_end(ap);
        if (mode == 0 && captured_x3 != 0) mode = (int)captured_x3;
    }
    return internal_openat(translate_at_fd(fd), path, flags, mode);
}

/* Record the requested class on files this call created; failures are
 * ignored so filesystems without user xattrs keep the file usable. */
static long file_protection_class(int fd, int cmd, int value);
static int dprotected_apply_class(int fd, int flags, int class) {
    if (fd >= 0 && (flags & 0x0200) && class > 0 && class <= 7) file_protection_class(fd, 64, class);
    return fd;
}

int lsk_open_dprotected_np(const char *path, int flags, int class, int dpflags, ...) __asm__("_open_dprotected_np");
int lsk_open_dprotected_np(const char *path, int flags, int class, int dpflags, ...) {
    (void)dpflags;
    register long reg_x4 __asm__("x4");
    long captured_x4 = reg_x4;
    int mode = 0;
    if (flags & 0x0200) {
        va_list ap;
        va_start(ap, dpflags);
        mode = va_arg(ap, int);
        va_end(ap);
        if (mode == 0 && captured_x4 != 0) mode = (int)captured_x4;
    }
    return dprotected_apply_class(internal_openat(AT_FDCWD, path, flags, mode), flags, class);
}
int lsk_open_dprotected_np_m(const char *path, int flags, int class, int dpflags, ...) __asm__("___open_dprotected_np");
int lsk_open_dprotected_np_m(const char *path, int flags, int class, int dpflags, ...) {
    (void)dpflags;
    register long reg_x4 __asm__("x4");
    long captured_x4 = reg_x4;
    int mode = 0;
    if (flags & 0x0200) {
        va_list ap;
        va_start(ap, dpflags);
        mode = va_arg(ap, int);
        va_end(ap);
        if (mode == 0 && captured_x4 != 0) mode = (int)captured_x4;
    }
    return dprotected_apply_class(internal_openat(AT_FDCWD, path, flags, mode), flags, class);
}

int lsk_openat_dprotected_np(int fd, const char *path, int flags, int class, int dpflags, ...) __asm__("_openat_dprotected_np");
int lsk_openat_dprotected_np(int fd, const char *path, int flags, int class, int dpflags, ...) {
    (void)dpflags;
    register long reg_x5 __asm__("x5");
    long captured_x5 = reg_x5;
    int mode = 0;
    if (flags & 0x0200) {
        va_list ap;
        va_start(ap, dpflags);
        mode = va_arg(ap, int);
        va_end(ap);
        if (mode == 0 && captured_x5 != 0) mode = (int)captured_x5;
    }
    return dprotected_apply_class(internal_openat(translate_at_fd(fd), path, flags, mode), flags, class);
}
int lsk_openat_dprotected_np_m(int fd, const char *path, int flags, int class, int dpflags, ...) __asm__("___openat_dprotected_np");
int lsk_openat_dprotected_np_m(int fd, const char *path, int flags, int class, int dpflags, ...) {
    (void)dpflags;
    register long reg_x5 __asm__("x5");
    long captured_x5 = reg_x5;
    int mode = 0;
    if (flags & 0x0200) {
        va_list ap;
        va_start(ap, dpflags);
        mode = va_arg(ap, int);
        va_end(ap);
        if (mode == 0 && captured_x5 != 0) mode = (int)captured_x5;
    }
    return dprotected_apply_class(internal_openat(translate_at_fd(fd), path, flags, mode), flags, class);
}

int lsk_guarded_open_np(const char *path, const void *guard, unsigned int guardflags, int flags, ...) __asm__("_guarded_open_np");
int lsk_guarded_open_np(const char *path, const void *guard, unsigned int guardflags, int flags, ...) {
    (void)guard; (void)guardflags;
    register long reg_x4 __asm__("x4");
    long captured_x4 = reg_x4;
    int mode = 0;
    if (flags & 0x0200) {
        va_list ap;
        va_start(ap, flags);
        mode = va_arg(ap, int);
        va_end(ap);
        if (mode == 0 && captured_x4 != 0) mode = (int)captured_x4;
    }
    return internal_openat(AT_FDCWD, path, flags, mode);
}
int lsk_guarded_open_np_m(const char *path, const void *guard, unsigned int guardflags, int flags, ...) __asm__("___guarded_open_np");
int lsk_guarded_open_np_m(const char *path, const void *guard, unsigned int guardflags, int flags, ...) {
    (void)guard; (void)guardflags;
    register long reg_x4 __asm__("x4");
    long captured_x4 = reg_x4;
    int mode = 0;
    if (flags & 0x0200) {
        va_list ap;
        va_start(ap, flags);
        mode = va_arg(ap, int);
        va_end(ap);
        if (mode == 0 && captured_x4 != 0) mode = (int)captured_x4;
    }
    return internal_openat(AT_FDCWD, path, flags, mode);
}

int lsk_guarded_open_dprotected_np(const char *path, const void *guard, unsigned int guardflags, int flags, int class, int dpflags, ...) __asm__("_guarded_open_dprotected_np");
int lsk_guarded_open_dprotected_np(const char *path, const void *guard, unsigned int guardflags, int flags, int class, int dpflags, ...) {
    (void)guard; (void)guardflags; (void)dpflags;
    register long reg_x6 __asm__("x6");
    long captured_x6 = reg_x6;
    int mode = 0;
    if (flags & 0x0200) {
        va_list ap;
        va_start(ap, dpflags);
        mode = va_arg(ap, int);
        va_end(ap);
        if (mode == 0 && captured_x6 != 0) mode = (int)captured_x6;
    }
    return dprotected_apply_class(internal_openat(AT_FDCWD, path, flags, mode), flags, class);
}
int lsk_guarded_open_dprotected_np_m(const char *path, const void *guard, unsigned int guardflags, int flags, int class, int dpflags, ...) __asm__("___guarded_open_dprotected_np");
int lsk_guarded_open_dprotected_np_m(const char *path, const void *guard, unsigned int guardflags, int flags, int class, int dpflags, ...) {
    (void)guard; (void)guardflags; (void)dpflags;
    register long reg_x6 __asm__("x6");
    long captured_x6 = reg_x6;
    int mode = 0;
    if (flags & 0x0200) {
        va_list ap;
        va_start(ap, dpflags);
        mode = va_arg(ap, int);
        va_end(ap);
        if (mode == 0 && captured_x6 != 0) mode = (int)captured_x6;
    }
    return dprotected_apply_class(internal_openat(AT_FDCWD, path, flags, mode), flags, class);
}

int lsk_open_extended(const char *path, int flags, int uid, int gid, int mode, void *xsecurity) __asm__("___open_extended");
int lsk_open_extended(const char *path, int flags, int uid, int gid, int mode, void *xsecurity) {
    (void)uid; (void)gid; (void)xsecurity;
    return internal_openat(AT_FDCWD, path, flags, mode);
}

int lsk_openat_authenticated_np(int fd, const char *path, int flags, ...) __asm__("_openat_authenticated_np");
int lsk_openat_authenticated_np(int fd, const char *path, int flags, ...) {
    register long reg_x3 __asm__("x3");
    long captured_x3 = reg_x3;
    int mode = 0;
    if (flags & 0x0200) {
        va_list ap;
        va_start(ap, flags);
        mode = va_arg(ap, int);
        va_end(ap);
        if (mode == 0 && captured_x3 != 0) mode = (int)captured_x3;
    }
    return internal_openat(translate_at_fd(fd), path, flags, mode);
}

/* Serialize a timed lock's nonblocking attempts with guest closes. Closing
 * any descriptor for an inode can release the process's POSIX locks, so a
 * temporary dup/close isn't a safe way to pin even an OFD request. */
struct record_waiter {
    int fd;
    struct record_waiter *next;
};
static struct record_waiter *record_waiters;
static int record_waiters_mutex;

static void record_waiters_lock(void) {
    int unlocked = 0;
    lsk_kenter();
    if (__atomic_compare_exchange_n(&record_waiters_mutex, &unlocked, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return;
    while (__atomic_exchange_n(&record_waiters_mutex, 2, __ATOMIC_ACQUIRE))
        sys6(SYS_futex, (long)&record_waiters_mutex, FUTEX_WAIT_PRIVATE, 2, 0, 0, 0);
}

static void record_waiters_unlock(void) {
    if (__atomic_exchange_n(&record_waiters_mutex, 0, __ATOMIC_RELEASE) == 2)
        sys6(SYS_futex, (long)&record_waiters_mutex, FUTEX_WAKE_PRIVATE, 1, 0, 0, 0);
    lsk_kexit();
}

static void invalidate_record_waiters(int fd) {
    for (struct record_waiter *w = record_waiters; w; w = w->next) {
        if (w->fd == fd) w->fd = -1;
    }
}

#ifndef __APPLE__
#pragma weak ipc_relay_fd_owned
#endif
int ipc_relay_fd_owned(int fd);
extern const char *lsk_getenv(const char *);
/* EBADF for a guest close/dup2 aimed at an LSK Mach-relay socket. */
static int relay_fd_guard(int fd, const char *op) {
#ifndef __APPLE__
    if (!ipc_relay_fd_owned) return 0;
#endif
    if (!ipc_relay_fd_owned(fd)) return 0;
    const char *t = lsk_getenv("IOSWINE_WEBKIT_REPLY_TRACE");
    if (t && t[0] == '1' && !t[1]) {
        static const char hex[] = "0123456789abcdef";
        char b[96] = "[webkit] guest ", *q = b + 15;
        while (*op) *q++ = *op++;
        const char *m = " of relay fd blocked lr=0x";
        while (*m) *q++ = *m++;
        uintptr_t lr = (uintptr_t)__builtin_return_address(1);
#if defined(__aarch64__)
        __asm__ volatile("xpaci %0" : "+r"(lr));
#endif
        for (int i = 9; i >= 0; --i) *q++ = hex[(lr >> (4 * i)) & 15];
        *q++ = '\n';
        sys_write(2, b, (size_t)(q - b));
    }
    set_errno(9 /* EBADF */);
    return 1;
}

int lsk_close(int fd) __asm__("_close");
int lsk_close(int fd) {
    if (relay_fd_guard(fd, "close")) return -1;
    extern long kevent_close_fd(int fd);
    record_waiters_lock();
    invalidate_record_waiters(fd);
    long ret = kevent_close_fd(fd);
    record_waiters_unlock();
    if (ret < 0) {
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    return 0;
}

int lsk_close_nocancel(int fd) __asm__("_close$NOCANCEL");
int lsk_close_nocancel(int fd) {
    return lsk_close(fd);
}
int lsk_close_nocancel_m(int fd) __asm__("___close_nocancel");
int lsk_close_nocancel_m(int fd) {
    return lsk_close(fd);
}

/* ---------- unlink / rename / truncate / sync / chmod / mkdir ---------- */

int lsk_unlink(const char *path) __asm__("_unlink");
int lsk_unlink(const char *path) {
    char rbuf[LSK_PATH_MAX];
    path = lsk_path_remap(path, rbuf, sizeof(rbuf));
    long ret = sys3(SYS_unlinkat, AT_FDCWD, (long)path, 0);
    if (ret < 0) {
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    return 0;
}
int lsk_unlink_m(const char *path) __asm__("___unlink");
int lsk_unlink_m(const char *path) {
    return lsk_unlink(path);
}

int lsk_unlinkat(int fd, const char *path, int flag) __asm__("_unlinkat");
int lsk_unlinkat(int fd, const char *path, int flag) {
    char rbuf[LSK_PATH_MAX];
    path = lsk_path_remap(path, rbuf, sizeof(rbuf));
    long ret = sys3(SYS_unlinkat, translate_at_fd(fd), (long)path, translate_at_flags(flag));
    if (ret < 0) {
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    return 0;
}
int lsk_unlinkat_m(int fd, const char *path, int flag) __asm__("___unlinkat");
int lsk_unlinkat_m(int fd, const char *path, int flag) {
    return lsk_unlinkat(fd, path, flag);
}

int lsk_rmdir(const char *path) __asm__("_rmdir");
int lsk_rmdir(const char *path) {
    char rbuf[LSK_PATH_MAX];
    path = lsk_path_remap(path, rbuf, sizeof(rbuf));
    long ret = sys3(SYS_unlinkat, AT_FDCWD, (long)path, 0x200 /* AT_REMOVEDIR */);
    if (ret < 0) {
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    return 0;
}
int lsk_rmdir_m(const char *path) __asm__("___rmdir");
int lsk_rmdir_m(const char *path) {
    return lsk_rmdir(path);
}

int lsk_rename(const char *oldpath, const char *newpath) __asm__("_rename");
int lsk_rename(const char *oldpath, const char *newpath) {
    char rbuf1[LSK_PATH_MAX], rbuf2[LSK_PATH_MAX];
    oldpath = lsk_path_remap(oldpath, rbuf1, sizeof(rbuf1));
    newpath = lsk_path_remap(newpath, rbuf2, sizeof(rbuf2));
    long ret = sys4(SYS_renameat, AT_FDCWD, (long)oldpath, AT_FDCWD, (long)newpath);
    if (ret < 0) {
        /* Fallback to renameat2 */
        long ret2 = sys5(SYS_renameat2, AT_FDCWD, (long)oldpath, AT_FDCWD, (long)newpath, 0);
        if (ret2 < 0) {
            set_errno(linux_to_darwin_errno(ret2));
            return -1;
        }
        return 0;
    }
    return 0;
}
int lsk_rename_m(const char *oldpath, const char *newpath) __asm__("___rename");
int lsk_rename_m(const char *oldpath, const char *newpath) {
    return lsk_rename(oldpath, newpath);
}

int lsk_renameat(int oldfd, const char *oldpath, int newfd, const char *newpath) __asm__("_renameat");
int lsk_renameat(int oldfd, const char *oldpath, int newfd, const char *newpath) {
    char rbuf1[LSK_PATH_MAX], rbuf2[LSK_PATH_MAX];
    oldpath = lsk_path_remap(oldpath, rbuf1, sizeof(rbuf1));
    newpath = lsk_path_remap(newpath, rbuf2, sizeof(rbuf2));
    long ret = sys4(SYS_renameat, translate_at_fd(oldfd), (long)oldpath, translate_at_fd(newfd), (long)newpath);
    if (ret < 0) {
        long ret2 = sys5(SYS_renameat2, translate_at_fd(oldfd), (long)oldpath, translate_at_fd(newfd), (long)newpath, 0);
        if (ret2 < 0) {
            set_errno(linux_to_darwin_errno(ret2));
            return -1;
        }
        return 0;
    }
    return 0;
}
int lsk_renameat_m(int oldfd, const char *oldpath, int newfd, const char *newpath) __asm__("___renameat");
int lsk_renameat_m(int oldfd, const char *oldpath, int newfd, const char *newpath) {
    return lsk_renameat(oldfd, oldpath, newfd, newpath);
}

int lsk_renameatx_np(int oldfd, const char *oldpath, int newfd, const char *newpath, unsigned int flags) __asm__("_renameatx_np");
int lsk_renameatx_np(int oldfd, const char *oldpath, int newfd, const char *newpath, unsigned int flags) {
    char rbuf1[LSK_PATH_MAX], rbuf2[LSK_PATH_MAX];
    oldpath = lsk_path_remap(oldpath, rbuf1, sizeof(rbuf1));
    newpath = lsk_path_remap(newpath, rbuf2, sizeof(rbuf2));
    unsigned int lflags = 0;
    if (flags & 2 /* RENAME_SWAP */) lflags |= 2 /* RENAME_EXCHANGE */;
    if (flags & 4 /* RENAME_EXCL */) lflags |= 1 /* RENAME_NOREPLACE */;
    long ret = sys5(SYS_renameat2, translate_at_fd(oldfd), (long)oldpath, translate_at_fd(newfd), (long)newpath, lflags);
    if (ret < 0) {
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    return 0;
}
int lsk_renameatx_np_m(int oldfd, const char *oldpath, int newfd, const char *newpath, unsigned int flags) __asm__("___renameatx_np");
int lsk_renameatx_np_m(int oldfd, const char *oldpath, int newfd, const char *newpath, unsigned int flags) {
    return lsk_renameatx_np(oldfd, oldpath, newfd, newpath, flags);
}

int lsk_renamex_np(const char *from, const char *to, unsigned int flags) __asm__("_renamex_np");
int lsk_renamex_np(const char *from, const char *to, unsigned int flags) {
    return lsk_renameatx_np(-2 /* Darwin AT_FDCWD */, from, -2, to, flags);
}

int lsk_ftruncate(int fd, int64_t length) __asm__("_ftruncate");
int lsk_ftruncate(int fd, int64_t length) {
    long ret = sys2(SYS_ftruncate, fd, length);
    if (ret < 0) {
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    return 0;
}

int lsk_fsync(int fd) __asm__("_fsync");
int lsk_fsync(int fd) {
    long ret = sys1(SYS_fsync, fd);
    if (ret < 0) {
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    return 0;
}
int lsk_fsync_nocancel(int fd) __asm__("_fsync$NOCANCEL");
int lsk_fsync_nocancel(int fd) {
    return lsk_fsync(fd);
}
int lsk_fsync_nocancel_m(int fd) __asm__("___fsync_nocancel");
int lsk_fsync_nocancel_m(int fd) {
    return lsk_fsync(fd);
}

int lsk_truncate(const char *path, int64_t length) __asm__("_truncate");
int lsk_truncate(const char *path, int64_t length) {
    char rbuf[LSK_PATH_MAX];
    path = lsk_path_remap(path, rbuf, sizeof(rbuf));
    long ret = sys2(SYS_truncate, (long)path, length);
    if (ret < 0) {
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    return 0;
}

int lsk_fdatasync(int fd) __asm__("_fdatasync");
int lsk_fdatasync(int fd) {
    long ret = sys1(SYS_fdatasync, fd);
    if (ret < 0) {
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    return 0;
}

void lsk_sync(void) __asm__("_sync");
void lsk_sync(void) {
    sys0(SYS_sync);
}

int lsk_flock(int fd, int operation) __asm__("_flock");
int lsk_flock(int fd, int operation) {
    long ret = sys2(SYS_flock, fd, operation);
    if (ret < 0) {
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    return 0;
}

int lsk_fsctl(const char *path, unsigned long cmd, void *data, unsigned int options) __asm__("_fsctl");
int lsk_fsctl(const char *path, unsigned long cmd, void *data, unsigned int options) {
    (void)path; (void)data; (void)options;
    char gname[32];
    iosw_gap("syscall", iosw_gap_num(gname, sizeof(gname), "fsctl.", cmd, 1), NULL, IOSW_GAP_CALLER());
    set_errno(45 /* ENOTSUP */);
    return -1;
}

int lsk_ffsctl(int fd, unsigned long cmd, void *data, unsigned int options) __asm__("_ffsctl");
int lsk_ffsctl(int fd, unsigned long cmd, void *data, unsigned int options) {
    (void)fd; (void)data; (void)options;
    char gname[32];
    iosw_gap("syscall", iosw_gap_num(gname, sizeof(gname), "ffsctl.", cmd, 1), NULL, IOSW_GAP_CALLER());
    set_errno(45 /* ENOTSUP */);
    return -1;
}

int lsk_fchmod(int fd, int mode) __asm__("_fchmod");
int lsk_fchmod(int fd, int mode) {
    long ret = sys2(SYS_fchmod, fd, mode);
    if (ret < 0) {
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    return 0;
}
int lsk_fchmod_m(int fd, int mode) __asm__("___fchmod");
int lsk_fchmod_m(int fd, int mode) {
    return lsk_fchmod(fd, mode);
}

int lsk_fchmodat(int fd, const char *path, int mode, int flag) __asm__("_fchmodat");
int lsk_fchmodat(int fd, const char *path, int mode, int flag) {
    char rbuf[LSK_PATH_MAX];
    path = lsk_path_remap(path, rbuf, sizeof(rbuf));
    long ret = sys4(SYS_fchmodat, translate_at_fd(fd), (long)path, mode, translate_at_flags(flag));
    if (ret < 0) {
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    return 0;
}

int lsk_mkdir(const char *path, int mode) __asm__("_mkdir");
int lsk_mkdir(const char *path, int mode) {
    char rbuf[LSK_PATH_MAX];
    path = lsk_path_remap(path, rbuf, sizeof(rbuf));
    long ret = sys3(SYS_mkdirat, AT_FDCWD, (long)path, mode);
    if (ret < 0) {
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    return 0;
}

int lsk_mkdirat(int fd, const char *path, int mode) __asm__("_mkdirat");
int lsk_mkdirat(int fd, const char *path, int mode) {
    char rbuf[LSK_PATH_MAX];
    path = lsk_path_remap(path, rbuf, sizeof(rbuf));
    long ret = sys3(SYS_mkdirat, translate_at_fd(fd), (long)path, mode);
    if (ret < 0) {
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    return 0;
}

int lsk_chdir(const char *path) __asm__("_chdir");
int lsk_chdir(const char *path) {
    char rbuf[LSK_PATH_MAX];
    path = lsk_path_remap(path, rbuf, sizeof(rbuf));
    long ret = sys1(49 /* SYS_chdir */, (long)path);
    if (ret < 0) {
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    return 0;
}

int lsk_fchdir(int fd) __asm__("_fchdir");
int lsk_fchdir(int fd) {
    long ret = sys1(50 /* SYS_fchdir */, fd);
    if (ret < 0) {
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    return 0;
}

int64_t lsk_lseek(int fd, int64_t offset, int whence) __asm__("_lseek");
int64_t lsk_lseek(int fd, int64_t offset, int whence) {
    long ret = sys3(SYS_lseek, fd, offset, whence);
    if (ret < 0) {
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    return ret;
}

int64_t lsk_lseek_m(int fd, int64_t offset, int whence) __asm__("___lseek");
int64_t lsk_lseek_m(int fd, int64_t offset, int whence) {
    return lsk_lseek(fd, offset, whence);
}

int64_t lsk_lseek_nocancel(int fd, int64_t offset, int whence) __asm__("_lseek$NOCANCEL");
int64_t lsk_lseek_nocancel(int fd, int64_t offset, int whence) {
    return lsk_lseek(fd, offset, whence);
}

/* Linux has no timed record-lock command. Try the real nonblocking lock,
 * sleeping between conflicts until the relative monotonic timeout expires. */
static long wait_record_lock(struct record_waiter *w, int cmd, const struct linux_flock *lock,
                             const struct darwin_timespec *timeout) {
    const long billion = 1000000000;
    if (timeout->tv_sec < 0 || timeout->tv_nsec < 0 || timeout->tv_nsec >= billion)
        return -22; /* EINVAL */

    struct darwin_timespec now;
    long ret = sys2(SYS_clock_gettime, 1 /* CLOCK_MONOTONIC */, &now);
    if (ret < 0) return ret;
    uint64_t deadline_sec = (uint64_t)now.tv_sec + timeout->tv_sec;
    long deadline_nsec = now.tv_nsec + timeout->tv_nsec;
    if (deadline_nsec >= billion) {
        deadline_sec++;
        deadline_nsec -= billion;
    }
    /* XNU lockf sleeps without a deadline for an all-zero timespec. */
    if (!timeout->tv_sec && !timeout->tv_nsec) deadline_sec = UINT64_MAX;

    for (;;) {
        ret = sys3(SYS_fcntl, w->fd, cmd, lock);
        if (ret != -11 && ret != -13) return ret; /* EAGAIN / EACCES: lock conflict */
        ret = sys2(SYS_clock_gettime, 1, &now);
        if (ret < 0) return ret;
        uint64_t sec = (uint64_t)now.tv_sec;
        if (sec > deadline_sec || (sec == deadline_sec && now.tv_nsec >= deadline_nsec))
            return -110; /* Linux ETIMEDOUT -> Darwin 60 */
        struct darwin_timespec pause = { 0, 5000000 }; /* retry at most every 5 ms */
        if (deadline_sec - sec <= 1) {
            long remaining = (long)(deadline_sec - sec) * billion + deadline_nsec - now.tv_nsec;
            if (remaining < pause.tv_nsec) pause.tv_nsec = remaining;
        }
        record_waiters_unlock();
        ret = sys2(SYS_nanosleep, &pause, 0);
        record_waiters_lock();
        if (ret < 0) return ret; /* includes EINTR */
    }
}

static long timed_record_lock(int fd, int cmd, const struct linux_flock *lock,
                              const struct darwin_timespec *timeout) {
    record_waiters_lock();
    struct record_waiter w = { fd, record_waiters };
    record_waiters = &w;
    long ret = wait_record_lock(&w, cmd, lock, timeout);
    struct record_waiter **p = &record_waiters;
    while (*p != &w) p = &(*p)->next;
    *p = w.next;
    record_waiters_unlock();
    return ret;
}

static long file_protection_class(int fd, int cmd, int value);

static long read_fd_link(int fd, char *out, size_t cap) {
    if (fd < 0) return -9; /* EBADF */
    char procfd[40] = "/proc/self/fd/";
    char digits[12];
    size_t n = 0, pos = sizeof("/proc/self/fd/") - 1;
    do {
        digits[n++] = '0' + fd % 10;
        fd /= 10;
    } while (fd);
    while (n) procfd[pos++] = digits[--n];
    procfd[pos] = '\0';

    return sys4(SYS_readlinkat, AT_FDCWD, procfd, out, cap);
}

static int fcntl_impl(int fd, int cmd, long arg) {
    if (cmd == 63 /* F_GETPROTECTIONCLASS */ || cmd == 64 /* F_SETPROTECTIONCLASS */) {
        long ret = file_protection_class(fd, cmd, (int)arg);
        if (ret < 0) { set_errno(linux_to_darwin_errno(ret)); return -1; }
        return (int)ret;
    }
    if (cmd == 50 /* F_GETPATH */ || cmd == 102 /* F_GETPATH_NOFIRMLINK */) {
        if (!arg) {
            set_errno(14); /* EFAULT */
            return -1;
        }
        char *out = (char *)arg;
        long len = read_fd_link(fd, out, LSK_PATH_MAX - 1);
        if (len < 0) { set_errno(linux_to_darwin_errno(len)); return -1; }
        out[len] = '\0';
        lsk_path_unmap_inplace(out);
        return 0;
    }

    if (cmd == 3 /* F_GETFL */) {
        long ret = sys3(SYS_fcntl, fd, 3, 0);
        if (ret < 0) {
            set_errno(linux_to_darwin_errno(ret));
            return -1;
        }
        int dflags = 0;
        if ((ret & 3) == 0) dflags |= 0;
        else if ((ret & 3) == 1) dflags |= 1;
        else if ((ret & 3) == 2) dflags |= 2;
        if (ret & 04000) dflags |= 0x0004;       /* O_NONBLOCK */
        if (ret & 02000) dflags |= 0x0008;       /* O_APPEND */
        if (ret & 020000) dflags |= 0x0040;      /* O_ASYNC */
        if (ret & 04010000) dflags |= 0x0080;    /* O_FSYNC / O_SYNC */
        if (ret & 02000000) dflags |= 0x1000000; /* O_CLOEXEC */
        return dflags;
    }

    if (cmd == 4 /* F_SETFL */) {
        int larg = 0;
        if ((arg & 3) == 0) larg |= 0;
        else if ((arg & 3) == 1) larg |= 1;
        else if ((arg & 3) == 2) larg |= 2;
        if (arg & 0x0004) larg |= 04000;
        if (arg & 0x0008) larg |= 02000;
        if (arg & 0x0040) larg |= 020000;
        if (arg & 0x0080) larg |= 04010000;
        if (arg & 0x1000000) larg |= 02000000;
        long ret = sys3(SYS_fcntl, fd, 4, larg);
        if (ret < 0) {
            set_errno(linux_to_darwin_errno(ret));
            return -1;
        }
        return 0;
    }

    int timed = cmd == 10 /* F_SETLKWTIMEOUT */ || cmd == 93 /* F_OFD_SETLKWTIMEOUT */;
    if (cmd == 7 /* F_GETLK */ || cmd == 8 /* F_SETLK */ || cmd == 9 /* F_SETLKW */ || timed ||
        cmd == 90 /* F_OFD_SETLK */ || cmd == 91 /* F_OFD_SETLKW */ || cmd == 92 /* F_OFD_GETLK */) {
        if (!arg) {
            set_errno(14); /* EFAULT */
            return -1;
        }
        struct darwin_flock *df = (struct darwin_flock *)arg;
        struct darwin_flocktimeout ft;
        if (timed) {
            long ret = lsk_copy_bytes(&ft, df, sizeof(ft));
            if (ret < 0) {
                set_errno(linux_to_darwin_errno(ret));
                return -1;
            }
            df = &ft.fl;
        }
        struct linux_flock lf;
        lf._pad = 0;
        lf._pad2 = 0;
        lf.l_whence = df->l_whence;
        lf.l_start = df->l_start;
        lf.l_len = df->l_len;
        lf.l_pid = df->l_pid;
        if (df->l_type == 1 /* Darwin F_RDLCK */) lf.l_type = 0 /* Linux F_RDLCK */;
        else if (df->l_type == 3 /* Darwin F_WRLCK */) lf.l_type = 1 /* Linux F_WRLCK */;
        else if (df->l_type == 2 /* Darwin F_UNLCK */) lf.l_type = 2 /* Linux F_UNLCK */;
        else { set_errno(22); return -1; }

        int lcmd;
        if (cmd == 7) lcmd = 5;           /* Linux F_GETLK */
        else if (cmd == 8 || cmd == 10) lcmd = 6; /* Linux F_SETLK */
        else if (cmd == 9) lcmd = 7;      /* Linux F_SETLKW */
        else if (cmd == 90 || cmd == 93) lcmd = 37; /* Linux F_OFD_SETLK */
        else if (cmd == 91) lcmd = 38;    /* Darwin F_OFD_SETLKW -> Linux F_OFD_SETLKW */
        else lcmd = 36;                   /* Darwin F_OFD_GETLK  -> Linux F_OFD_GETLK */
        if (cmd >= 90) lf.l_pid = 0;      /* Linux OFD locks require l_pid == 0 (EINVAL otherwise) */

        long ret = timed ? timed_record_lock(fd, lcmd, &lf, &ft.timeout)
                         : sys3(SYS_fcntl, fd, lcmd, (long)&lf);
        if (ret < 0) {
            set_errno(linux_to_darwin_errno(ret));
            return -1;
        }
        if (cmd == 7 /* F_GETLK */ || cmd == 92 /* F_OFD_GETLK */) {
            df->l_whence = lf.l_whence;
            df->l_start = lf.l_start;
            df->l_len = lf.l_len;
            df->l_pid = lf.l_pid;
            if (lf.l_type == 0 /* Linux F_RDLCK */) df->l_type = 1 /* Darwin F_RDLCK */;
            else if (lf.l_type == 1 /* Linux F_WRLCK */) df->l_type = 3 /* Darwin F_WRLCK */;
            else if (lf.l_type == 2 /* Linux F_UNLCK */) df->l_type = 2 /* Darwin F_UNLCK */;
            else df->l_type = lf.l_type;
        }
        return 0;
    }

    if (cmd == 51 /* F_FULLFSYNC */ || cmd == 85 /* F_BARRIERFSYNC */) {
        long ret = sys1(SYS_fsync, fd);
        if (ret < 0) {
            set_errno(linux_to_darwin_errno(ret));
            return -1;
        }
        return 0;
    }

    if (cmd == 42 /* F_PREALLOCATE */) {
        if (arg) {
            struct darwin_fstore {
                uint32_t fst_flags;
                int32_t fst_posmode;
                int64_t fst_offset;
                int64_t fst_length;
                int64_t fst_bytesalloc;
            } *fst = (struct darwin_fstore *)arg;
            long ret = sys4(SYS_fallocate, fd, 0, fst->fst_offset, fst->fst_length);
            if (ret == 0) {
                fst->fst_bytesalloc = fst->fst_length;
                return 0;
            }
        }
        return 0;
    }

    if (cmd == 67 /* F_DUPFD_CLOEXEC */) {
        long ret = sys3(SYS_fcntl, fd, 1030 /* Linux F_DUPFD_CLOEXEC */, arg);
        if (ret < 0) {
            set_errno(linux_to_darwin_errno(ret));
            return -1;
        }
        lsk_sock_fd_invalidate((int)ret);
        return (int)ret;
    }

    if (cmd == 73 /* F_SETNOSIGPIPE */ || cmd == 74 /* F_GETNOSIGPIPE */ ||
        cmd == 48 /* F_NOCACHE */ || cmd == 55 /* F_GLOBAL_NOCACHE */ || cmd == 44 /* F_RDADVISE */) {
        return 0;
    }

    /* Darwin F_GETOWN/F_SETOWN share 5/6 with Linux F_GETLK/F_SETLK, which
     * would read the pid argument as a struct flock pointer. */
    if (cmd == 5 /* F_GETOWN */ || cmd == 6 /* F_SETOWN */) {
        long ret = sys3(SYS_fcntl, fd, cmd == 5 ? 9 /* Linux F_GETOWN */ : 8 /* Linux F_SETOWN */, arg);
        if (ret < 0) {
            set_errno(linux_to_darwin_errno(ret));
            return -1;
        }
        return (int)ret;
    }

    /* F_SINGLE_WRITER (76, SQLite/CoreData hint), F_SETCONFINED (95) and
     * F_GETCONFINED (96, libxpc/Foundation fd confinement against fork and
     * fd passing) have no Linux analogue and Linux numbers 76/95/96 are not
     * fcntl commands: validate the descriptor and report success (nothing
     * here passes fds to other processes, so confinement holds trivially). */
    if (cmd == 76 || cmd == 95 || cmd == 96) {
        long ret = sys3(SYS_fcntl, fd, 1 /* F_GETFD */, 0);
        if (ret < 0) {
            set_errno(linux_to_darwin_errno(ret));
            return -1;
        }
        return 0;
    }

    /* Only F_DUPFD/F_GETFD/F_SETFD share their number with Linux; anything
     * else reaching the raw passthrough is an untranslated Darwin command. */
    if (cmd > 2) {
        char gname[32];
        iosw_gap("syscall", iosw_gap_num(gname, sizeof(gname), "fcntl.", (uint32_t)cmd, 0), NULL, 0);
    }
    long ret = sys3(SYS_fcntl, fd, cmd, arg);
    if (ret < 0) {
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    if (cmd == 0 /* F_DUPFD */) lsk_sock_fd_invalidate((int)ret);
    return (int)ret;
}

/* Public Darwin arm64 varargs are on the stack; the private syscall
 * entries __fcntl{,_nocancel} take a fixed third argument in x2. */
static long fcntl_stack_arg(int cmd, va_list ap) {
    switch (cmd) {
        case 1: case 3: case 5: /* GETFD/GETFL/GETOWN */
        case 51: case 63: case 74: case 77: case 85: case 96: /* sync or get */
            return 0;
        case 0: case 2: case 4: case 6: /* DUPFD/SETFD/SETFL/SETOWN */
        case 45: case 48: case 55: case 62: case 64: case 67:
        case 70: case 73: case 76: case 95:
            return va_arg(ap, int);
        default:
            return (long)va_arg(ap, void *);
    }
}

int lsk_fcntl(int fd, int cmd, ...) __asm__("_fcntl");
int lsk_fcntl(int fd, int cmd, ...) {
    va_list ap;
    va_start(ap, cmd);
    long arg = fcntl_stack_arg(cmd, ap);
    va_end(ap);
    return fcntl_impl(fd, cmd, arg);
}

int lsk_fcntl_m(int fd, int cmd, long arg) __asm__("___fcntl");
int lsk_fcntl_m(int fd, int cmd, long arg) {
    return fcntl_impl(fd, cmd, arg);
}

int lsk_fcntl_nocancel(int fd, int cmd, ...) __asm__("_fcntl$NOCANCEL");
int lsk_fcntl_nocancel(int fd, int cmd, ...) {
    va_list ap;
    va_start(ap, cmd);
    long arg = fcntl_stack_arg(cmd, ap);
    va_end(ap);
    return fcntl_impl(fd, cmd, arg);
}
int lsk_fcntl_nocancel_m(int fd, int cmd, long arg) __asm__("___fcntl_nocancel");
int lsk_fcntl_nocancel_m(int fd, int cmd, long arg) {
    return fcntl_impl(fd, cmd, arg);
}

int lsk_dup(int fd) __asm__("_dup");
int lsk_dup(int fd) {
    long ret = sys3(SYS_fcntl, fd, 0 /* F_DUPFD */, 0);
    if (ret < 0) {
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    lsk_sock_fd_invalidate((int)ret);
    return (int)ret;
}

int lsk_dup2(int oldfd, int newfd) __asm__("_dup2");
int lsk_dup2(int oldfd, int newfd) {
    extern long kevent_dup2_fd(int, int);
    if (oldfd != newfd && relay_fd_guard(newfd, "dup2")) return -1;
    record_waiters_lock();
    long ret = kevent_dup2_fd(oldfd, newfd);
    if (ret >= 0 && oldfd != newfd) invalidate_record_waiters(newfd);
    record_waiters_unlock();
    if (ret < 0) {
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    return (int)ret;
}

int lsk_pipe(int fds[2]) __asm__("_pipe");
int lsk_pipe(int fds[2]) {
    long ret = sys2(SYS_pipe2, (long)fds, 0);
    if (ret < 0) {
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    lsk_sock_fd_mark_nonsock(fds[0]);
    lsk_sock_fd_mark_nonsock(fds[1]);
    return 0;
}

int lsk_pipe_m(int fds[2]) __asm__("___pipe");
int lsk_pipe_m(int fds[2]) {
    return lsk_pipe(fds);
}

/* POSIX shm */
int lsk_shm_open(const char *name, int oflag, int mode) __asm__("_shm_open");
int lsk_shm_open(const char *name, int oflag, int mode) {
    {   /* In-process cfprefsd generation page (memfd when /dev/shm is absent). */
        extern int cfprefsd_shm_fd(const char *name);
        const char *n = (name && name[0] == '/') ? name + 1 : name;
        int sfd = n ? cfprefsd_shm_fd(n) : -1;
        if (sfd >= 0) {
            long d = sys3(SYS_fcntl, sfd, 1030 /* F_DUPFD_CLOEXEC */, 0);
            if (d >= 0) {
                lsk_sock_fd_mark_nonsock((int)d);
                return (int)d;
            }
        }
    }
    int lflags = darwin_open_flags_to_linux(oflag);
    char path[128];
    const char prefix[] = "/dev/shm/";
    int i = 0;
    while (prefix[i] && i < 100) { path[i] = prefix[i]; i++; }
    if (name && name[0] == '/') name++;
    int j = 0;
    while (name && name[j] && i < 120) { path[i++] = name[j++]; }
    path[i] = '\0';

    long ret = sys4(SYS_openat, AT_FDCWD, (long)path, lflags, mode);
    if (ret < 0) {
        ret = sys2(279 /* SYS_memfd_create */, (long)(name ? name : "shm"), 0);
    }
    if (ret < 0) {
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    lsk_sock_fd_mark_nonsock((int)ret);
    return (int)ret;
}

int lsk_shm_open_m(const char *name, int oflag, int mode) __asm__("___shm_open");
int lsk_shm_open_m(const char *name, int oflag, int mode) {
    return lsk_shm_open(name, oflag, mode);
}

int lsk_shm_unlink(const char *name) __asm__("_shm_unlink");
int lsk_shm_unlink(const char *name) {
    (void)name;
    return 0;
}

/* Sockets live in bsd_sock.c so host tests can exercise them directly. */

/* ---------- Stat ---------- */

struct darwin_stat64 {
    int32_t   st_dev;
    uint16_t  st_mode;
    uint16_t  st_nlink;
    uint64_t  st_ino;
    uint32_t  st_uid;
    uint32_t  st_gid;
    int32_t   st_rdev;
    int32_t   __pad1;
    int64_t   st_atime;
    int64_t   st_atimensec;
    int64_t   st_mtime;
    int64_t   st_mtimensec;
    int64_t   st_ctime;
    int64_t   st_ctimensec;
    int64_t   st_birthtime;
    int64_t   st_birthtimensec;
    int64_t   st_size;
    int64_t   st_blocks;
    int32_t   st_blksize;
    uint32_t  st_flags;
    uint32_t  st_gen;
    int32_t   st_lspare;
    int64_t   st_qspare[2];
};

struct linux_stat64 {
    unsigned long  st_dev;
    unsigned long  st_ino;
    unsigned int   st_mode;
    unsigned int   st_nlink;
    unsigned int   st_uid;
    unsigned int   st_gid;
    unsigned long  st_rdev;
    unsigned long  __pad1;
    long           st_size;
    int            st_blksize;
    int            __pad2;
    long           st_blocks;
    long           st_atime;
    unsigned long  st_atimensec;
    long           st_mtime;
    unsigned long  st_mtimensec;
    long           st_ctime;
    unsigned long  st_ctimensec;
    unsigned int   __pad3[2];
};

/* SQLite propagates this vnode attribute to WAL sidecars. Keep the guest
 * class on the inode across close/rename; encryption remains host-managed. */
static long file_protection_class(int fd, int cmd, int value) {
    static const char name[] = "user.ioswine.protectionclass";
    struct linux_stat64 st;
    long ret = sys2(SYS_fstat, fd, &st);
    if (ret < 0) return ret;
    unsigned type = st.st_mode & 0170000;
    if (type != 0100000 && type != 0040000) return -9; /* EBADF */
    int min_class = type == 0040000 ? 0 : 1; /* DIR_NONE or class A */
    if (cmd == 63) {
        ret = sys4(10 /* Linux fgetxattr */, fd, name, &value, sizeof(value));
        if (ret == -61 /* ENODATA */) return type == 0040000 ? 0 : 4; /* class D (none) */
        if (ret < 0) return ret;
        if (ret != sizeof(value) || value < min_class || value > 7) return -5; /* EIO */
        return value;
    }
    if (value < min_class || value > 7 /* class CX */) return -22; /* EINVAL */
    return sys5(7 /* Linux fsetxattr */, fd, name, &value, sizeof(value), 0);
}

static void copy_linux_to_darwin_stat(const struct linux_stat64 *src, struct darwin_stat64 *dst) {
    if (!src || !dst) return;
    for (size_t i = 0; i < sizeof(struct darwin_stat64); i++) {
        ((char *)dst)[i] = 0;
    }
    dst->st_dev = (int32_t)src->st_dev;
    dst->st_mode = (uint16_t)src->st_mode;
    dst->st_nlink = (uint16_t)src->st_nlink;
    dst->st_ino = (uint64_t)src->st_ino;
    dst->st_uid = (uint32_t)src->st_uid;
    dst->st_gid = (uint32_t)src->st_gid;
    dst->st_rdev = (int32_t)src->st_rdev;
    dst->st_atime = (int64_t)src->st_atime;
    dst->st_atimensec = (int64_t)src->st_atimensec;
    dst->st_mtime = (int64_t)src->st_mtime;
    dst->st_mtimensec = (int64_t)src->st_mtimensec;
    dst->st_ctime = (int64_t)src->st_ctime;
    dst->st_ctimensec = (int64_t)src->st_ctimensec;
    dst->st_birthtime = (int64_t)src->st_ctime;
    dst->st_birthtimensec = (int64_t)src->st_ctimensec;
    dst->st_size = (int64_t)src->st_size;
    dst->st_blocks = (int64_t)src->st_blocks;
    dst->st_blksize = (int32_t)src->st_blksize;
}

int lsk_fstat(int fd, void *buf) __asm__("_fstat");
int lsk_fstat(int fd, void *buf) {
    struct linux_stat64 lst;
    long ret = sys2(SYS_fstat, fd, (long)&lst);
    if (ret < 0) {
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    copy_linux_to_darwin_stat(&lst, (struct darwin_stat64 *)buf);
    return 0;
}

int lsk_fstat64(int fd, void *buf) __asm__("_fstat64");
int lsk_fstat64(int fd, void *buf) {
    return lsk_fstat(fd, buf);
}

int lsk_stat(const char *path, void *buf) __asm__("_stat");
int lsk_stat(const char *path, void *buf) {
    char rbuf[LSK_PATH_MAX];
    path = lsk_path_remap(path, rbuf, sizeof(rbuf));
    struct linux_stat64 lst;
    long ret = sys4(SYS_newfstatat, AT_FDCWD, (long)path, (long)&lst, 0);
    if (ret < 0) {
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    copy_linux_to_darwin_stat(&lst, (struct darwin_stat64 *)buf);
    return 0;
}

int lsk_stat64(const char *path, void *buf) __asm__("_stat64");
int lsk_stat64(const char *path, void *buf) {
    return lsk_stat(path, buf);
}

int lsk_lstat(const char *path, void *buf) __asm__("_lstat");
int lsk_lstat(const char *path, void *buf) {
    char rbuf[LSK_PATH_MAX];
    path = lsk_path_remap(path, rbuf, sizeof(rbuf));
    struct linux_stat64 lst;
    long ret = sys4(SYS_newfstatat, AT_FDCWD, (long)path, (long)&lst, 0x100 /* AT_SYMLINK_NOFOLLOW */);
    if (ret < 0) {
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    copy_linux_to_darwin_stat(&lst, (struct darwin_stat64 *)buf);
    return 0;
}

int lsk_lstat64(const char *path, void *buf) __asm__("_lstat64");
int lsk_lstat64(const char *path, void *buf) {
    return lsk_lstat(path, buf);
}

static int finish_extended_stat(int rc, const struct darwin_stat64 *st,
                                void *buf, size_t *security_size) {
    const size_t no_acl = 0;
    if (rc < 0) return rc;
    if (lsk_copy_bytes(buf, st, sizeof(*st)) < 0 ||
        (security_size && lsk_copy_bytes(security_size, &no_acl, sizeof(no_acl)) < 0)) {
        set_errno(14); /* EFAULT */
        return -1;
    }
    return 0;
}

int lsk_stat64_extended(const char *path, void *buf, void *security, size_t *size) __asm__("___stat64_extended");
int lsk_stat64_extended(const char *path, void *buf, void *security, size_t *size) {
    struct darwin_stat64 st;
    (void)security;
    return finish_extended_stat(lsk_stat64(path, &st), &st, buf, size);
}

int lsk_lstat64_extended(const char *path, void *buf, void *security, size_t *size) __asm__("___lstat64_extended");
int lsk_lstat64_extended(const char *path, void *buf, void *security, size_t *size) {
    struct darwin_stat64 st;
    (void)security;
    return finish_extended_stat(lsk_lstat64(path, &st), &st, buf, size);
}

int lsk_fstat64_extended(int fd, void *buf, void *security, size_t *size) __asm__("___fstat64_extended");
int lsk_fstat64_extended(int fd, void *buf, void *security, size_t *size) {
    struct darwin_stat64 st;
    (void)security;
    return finish_extended_stat(lsk_fstat64(fd, &st), &st, buf, size);
}

int lsk_fstatat(int fd, const char *path, void *buf, int flag) __asm__("_fstatat");
int lsk_fstatat(int fd, const char *path, void *buf, int flag) {
    char rbuf[LSK_PATH_MAX];
    path = lsk_path_remap(path, rbuf, sizeof(rbuf));
    struct linux_stat64 lst;
    long ret = sys4(SYS_newfstatat, translate_at_fd(fd), (long)path, (long)&lst, translate_at_flags(flag));
    if (ret < 0) {
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    copy_linux_to_darwin_stat(&lst, (struct darwin_stat64 *)buf);
    return 0;
}

int lsk_fstatat_m(int fd, const char *path, void *buf, int flag) __asm__("___fstatat");
int lsk_fstatat_m(int fd, const char *path, void *buf, int flag) {
    return lsk_fstatat(fd, path, buf, flag);
}

int lsk_fstatat64(int fd, const char *path, void *buf, int flag) __asm__("_fstatat64");
int lsk_fstatat64(int fd, const char *path, void *buf, int flag) {
    return lsk_fstatat(fd, path, buf, flag);
}

int lsk_fstatat64_m(int fd, const char *path, void *buf, int flag) __asm__("___fstatat64");
int lsk_fstatat64_m(int fd, const char *path, void *buf, int flag) {
    return lsk_fstatat(fd, path, buf, flag);
}

/* ---------- getattrlist / setattrlist ---------- */

struct darwin_attrlist {
    uint16_t bitmapcount;
    uint16_t reserved;
    uint32_t commonattr;
    uint32_t volattr;
    uint32_t dirattr;
    uint32_t fileattr;
    uint32_t forkattr;
};

#define ATTR_CMN_NAME          0x00000001u
#define ATTR_CMN_FULLPATH      0x08000000u
#define ATTR_CMN_ERROR         0x20000000u
#define ATTR_CMN_RETURNED      0x80000000u
#define FSOPT_REPORT_FULLSIZE  0x00000004u
#define FSOPT_PACK_INVAL_ATTRS 0x00000008u
#define FSOPT_CMN_EXTENDED     0x00000020u

/* Darwin attribute slots are four-byte aligned, even for off_t and timespec. */
static void put_attr_u64(uint8_t *dst, uint64_t value) {
    __builtin_memcpy(dst, &value, sizeof(value));
}

static void put_attr_time(uint8_t *dst, long sec, long nsec) {
    struct darwin_timespec ts = { sec, nsec };
    __builtin_memcpy(dst, &ts, sizeof(ts));
}

/* Append string data after all the fixed-width attributes; the reference
 * offset is measured from the reference itself, not the start of the record. */
static size_t append_attr_string(uint8_t *buf, size_t bufsize, size_t offset,
                                 uint8_t *fixed, uint8_t *ref, const char *str) {
    size_t len = mystrlen(str) + 1;
    uint32_t ar[2] = { (uint32_t)(offset - (size_t)(ref - fixed)), (uint32_t)len };
    __builtin_memcpy(ref, ar, sizeof(ar));
    size_t padded = (len + 3) & ~(size_t)3;
    if (offset < bufsize) {
        size_t space = bufsize - offset;
        __builtin_memcpy(buf + offset, str, space < len ? space : len);
        for (size_t i = len; i < padded && i < space; i++) buf[offset + i] = 0;
    }
    return offset + padded;
}

static int pack_attrs(const struct linux_stat64 *st, const struct darwin_attrlist *alp,
                      const char *fullpath, void *buf, size_t bufsize, unsigned long options) {
    if (!buf) { set_errno(14); return -1; } /* EFAULT */
    if (bufsize < sizeof(uint32_t)) { set_errno(34); return -1; } /* ERANGE */
    if (alp->bitmapcount != 5) { set_errno(22); return -1; }
    int returned = (alp->commonattr & ATTR_CMN_RETURNED) != 0;
    int pack_invalid = (options & FSOPT_PACK_INVAL_ATTRS) != 0;
    int is_dir = ((st->st_mode & 0170000) == 0040000);
    int extended = (options & FSOPT_CMN_EXTENDED) != 0;
    /* XNU accepts extended common selectors alongside volume selectors, but
     * the volume record packs only the common and volume groups. */
    uint32_t ext_attrs = extended && !alp->volattr ? alp->forkattr : 0;
    if ((pack_invalid && (!returned || (!extended && alp->forkattr))) ||
        (!extended && (alp->commonattr & 0x00180000u /* GEN_COUNT, DOCUMENT_ID */)) ||
        (alp->forkattr & ~(extended ? 0x1ffcu : 3u)) ||
        (is_dir ? (alp->dirattr & ~0x3fu) : (alp->fileattr & ~0x363fu)) ||
        (alp->volattr & ~0xf0ffffffu) ||
        (alp->volattr && (alp->dirattr || alp->fileattr || (!extended && alp->forkattr)))) {
        char detail[96], part[24];
        size_t dl = 0;
        static const char *const tag[5] = { "cmn:", ",vol:", ",dir:", ",file:", ",fork:" };
        const uint32_t mask[5] = { alp->commonattr, alp->volattr, alp->dirattr, alp->fileattr, alp->forkattr };
        for (int i = 0; i < 5; i++)
            for (const char *p = iosw_gap_num(part, sizeof(part), tag[i], mask[i], 1); *p && dl + 1 < sizeof(detail);)
                detail[dl++] = *p++;
        detail[dl] = '\0';
        iosw_gap("syscall", "getattrlist", detail, 0);
        set_errno(22); /* unknown attribute or invalid combination */
        return -1;
    }
    /* The largest supported fixed layout is under 512 bytes: common header
     * and fields <= 308, file/dir <= 64, extended <= 80 (volume is separate).
     * Stage it so a four-byte FSOPT_REPORT_FULLSIZE probe sees the full size. */
    uint32_t fixed[128];
    uint8_t *ptr = (uint8_t *)fixed;
    uint8_t *end = ptr + sizeof(fixed);
    uint8_t *name_ref = NULL, *path_ref = NULL;

    uint32_t *length_ptr = (uint32_t *)ptr;
    ptr += sizeof(uint32_t);

    /* Only advertise fields this shim actually supplies. In particular an
     * absent ATTR_CMN_ERROR has no slot in a successful compact record. */
    uint32_t valid_cmn = alp->commonattr & (0x0007ffffu | 0x00200000u |
                                            0x06000000u | ATTR_CMN_FULLPATH | ATTR_CMN_RETURNED);
    if (pack_invalid) valid_cmn |= alp->commonattr & ATTR_CMN_ERROR;
    uint32_t valid_dir = alp->dirattr & 0x1bu;
    uint32_t valid_file = alp->fileattr & 0x63fu;
    /* Without a returned set, unavailable attributes cannot be identified by
     * the caller. ERROR is the one successful, zero-valued status field. */
    if (!returned && ((alp->commonattr & ~(valid_cmn | ATTR_CMN_ERROR)) || ext_attrs ||
                      (is_dir ? (alp->dirattr & ~valid_dir) : (alp->fileattr & ~valid_file)))) {
        set_errno(22);
        return -1;
    }
    int fixed_layout = !returned || pack_invalid;
    uint32_t cmn = fixed_layout ? alp->commonattr : valid_cmn;
    uint32_t dir = fixed_layout ? alp->dirattr : valid_dir;
    uint32_t file = fixed_layout ? alp->fileattr : valid_file;
    /* Only the volume capability structure is implemented. A compact record
     * can omit unavailable volume fields; never return shifted slots for a
     * fixed-layout volume request. ATTR_VOL_INFO is just a selector. */
    if (fixed_layout && (alp->volattr & ~0x80020000u)) { set_errno(22); return -1; }

    if (returned) {
        /* attribute_set_t is five bitmaps, without the attrlist input header. */
        uint32_t attrs[5] = { valid_cmn, alp->volattr & 0x00020000,
                              is_dir ? valid_dir : 0, is_dir ? 0 : valid_file, 0 };
        __builtin_memcpy(ptr, attrs, sizeof(attrs));
        ptr += sizeof(attrs);
    }

    if (cmn & ATTR_CMN_ERROR) {
        *(uint32_t *)ptr = 0;
        ptr += 4;
    }
    if (cmn & ATTR_CMN_NAME) {
        if (ptr + 8 > end) { set_errno(22); return -1; }
        name_ref = ptr;
        ptr += 8;
    }
    if (cmn & 0x00000002 /* ATTR_CMN_DEVID */) {
        if (ptr + 4 > end) { set_errno(22); return -1; }
        *(int32_t *)ptr = (int32_t)st->st_dev;
        ptr += 4;
    }
    if (cmn & 0x00000004 /* ATTR_CMN_FSID */) {
        if (ptr + 8 > end) { set_errno(22); return -1; }
        *(int32_t *)ptr = (int32_t)st->st_dev;
        *(int32_t *)(ptr + 4) = 0;
        ptr += 8;
    }
    if (cmn & 0x00000008 /* ATTR_CMN_OBJTYPE */) {
        if (ptr + 4 > end) { set_errno(22); return -1; }
        uint32_t objtype = 0;
        if ((st->st_mode & 0170000) == 0100000) objtype = 1; /* VREG */
        else if ((st->st_mode & 0170000) == 0040000) objtype = 2; /* VDIR */
        else if ((st->st_mode & 0170000) == 0060000) objtype = 3; /* VBLK */
        else if ((st->st_mode & 0170000) == 0020000) objtype = 4; /* VCHR */
        else if ((st->st_mode & 0170000) == 0120000) objtype = 5; /* VLNK */
        else if ((st->st_mode & 0170000) == 0140000) objtype = 6; /* VSOCK */
        else if ((st->st_mode & 0170000) == 0010000) objtype = 7; /* VFIFO */
        *(uint32_t *)ptr = objtype;
        ptr += 4;
    }
    if (cmn & 0x00000010 /* ATTR_CMN_OBJTAG */) {
        if (ptr + 4 > end) { set_errno(22); return -1; }
        *(uint32_t *)ptr = 1;
        ptr += 4;
    }
    if (cmn & 0x00000020 /* ATTR_CMN_OBJID */) {
        if (ptr + 8 > end) { set_errno(22); return -1; }
        put_attr_u64(ptr, (uint32_t)st->st_ino); /* fsobj_id_t: object + zero generation */
        ptr += 8;
    }
    if (cmn & 0x00000040 /* ATTR_CMN_OBJPERMANENTID */) {
        if (ptr + 8 > end) { set_errno(22); return -1; }
        put_attr_u64(ptr, (uint32_t)st->st_ino);
        ptr += 8;
    }
    if (cmn & 0x00000080 /* ATTR_CMN_PAROBJID */) {
        if (ptr + 8 > end) { set_errno(22); return -1; }
        put_attr_u64(ptr, 2);
        ptr += 8;
    }
    if (cmn & 0x00000100 /* ATTR_CMN_SCRIPT */) {
        if (ptr + 4 > end) { set_errno(22); return -1; }
        *(uint32_t *)ptr = 0;
        ptr += 4;
    }
    if (cmn & 0x00000200 /* ATTR_CMN_CRTIME */) {
        if (ptr + sizeof(struct darwin_timespec) > end) { set_errno(22); return -1; }
        put_attr_time(ptr, st->st_ctime, st->st_ctimensec);
        ptr += sizeof(struct darwin_timespec);
    }
    if (cmn & 0x00000400 /* ATTR_CMN_MODTIME */) {
        if (ptr + sizeof(struct darwin_timespec) > end) { set_errno(22); return -1; }
        put_attr_time(ptr, st->st_mtime, st->st_mtimensec);
        ptr += sizeof(struct darwin_timespec);
    }
    if (cmn & 0x00000800 /* ATTR_CMN_CHGTIME */) {
        if (ptr + sizeof(struct darwin_timespec) > end) { set_errno(22); return -1; }
        put_attr_time(ptr, st->st_ctime, st->st_ctimensec);
        ptr += sizeof(struct darwin_timespec);
    }
    if (cmn & 0x00001000 /* ATTR_CMN_ACCTIME */) {
        if (ptr + sizeof(struct darwin_timespec) > end) { set_errno(22); return -1; }
        put_attr_time(ptr, st->st_atime, st->st_atimensec);
        ptr += sizeof(struct darwin_timespec);
    }
    if (cmn & 0x00002000 /* ATTR_CMN_BKUPTIME */) {
        if (ptr + sizeof(struct darwin_timespec) > end) { set_errno(22); return -1; }
        put_attr_time(ptr, 0, 0);
        ptr += sizeof(struct darwin_timespec);
    }
    if (cmn & 0x00004000 /* ATTR_CMN_FNDRINFO */) {
        if (ptr + 32 > end) { set_errno(22); return -1; }
        for (int i = 0; i < 32; i++) ptr[i] = 0;
        ptr += 32;
    }
    if (cmn & 0x00008000 /* ATTR_CMN_OWNERID */) {
        if (ptr + 4 > end) { set_errno(22); return -1; }
        *(uint32_t *)ptr = st->st_uid;
        ptr += 4;
    }
    if (cmn & 0x00010000 /* ATTR_CMN_GRPID */) {
        if (ptr + 4 > end) { set_errno(22); return -1; }
        *(uint32_t *)ptr = st->st_gid;
        ptr += 4;
    }
    if (cmn & 0x00020000 /* ATTR_CMN_ACCESSMASK */) {
        if (ptr + 4 > end) { set_errno(22); return -1; }
        *(uint32_t *)ptr = st->st_mode; /* XNU includes S_IFMT in va_mode */
        ptr += 4;
    }
    if (cmn & 0x00040000 /* ATTR_CMN_FLAGS */) {
        if (ptr + 4 > end) { set_errno(22); return -1; }
        *(uint32_t *)ptr = 0;
        ptr += 4;
    }
    if (cmn & 0x00080000 /* ATTR_CMN_GEN_COUNT */) { *(uint32_t *)ptr = 0; ptr += 4; }
    if (cmn & 0x00100000 /* ATTR_CMN_DOCUMENT_ID */) { *(uint32_t *)ptr = 0; ptr += 4; }
    if (cmn & 0x00200000 /* ATTR_CMN_USERACCESS */) {
        if (ptr + 4 > end) { set_errno(22); return -1; }
        *(uint32_t *)ptr = 0x7;
        ptr += 4;
    }
    static const uint8_t zeros[32] = {0};
    if (cmn & 0x00400000 /* ATTR_CMN_EXTENDED_SECURITY */) { __builtin_memcpy(ptr, zeros, 8); ptr += 8; }
    if (cmn & 0x00800000 /* ATTR_CMN_UUID */) { __builtin_memcpy(ptr, zeros, 16); ptr += 16; }
    if (cmn & 0x01000000 /* ATTR_CMN_GRPUUID */) { __builtin_memcpy(ptr, zeros, 16); ptr += 16; }
    if (cmn & 0x02000000 /* ATTR_CMN_FILEID */) {
        if (ptr + 8 > end) { set_errno(22); return -1; }
        put_attr_u64(ptr, st->st_ino);
        ptr += 8;
    }
    if (cmn & 0x04000000 /* ATTR_CMN_PARENTID */) {
        if (ptr + 8 > end) { set_errno(22); return -1; }
        put_attr_u64(ptr, 2);
        ptr += 8;
    }
    if (cmn & ATTR_CMN_FULLPATH) {
        if (ptr + 8 > end) { set_errno(22); return -1; }
        path_ref = ptr;
        ptr += 8;
    }
    if (cmn & 0x10000000 /* ATTR_CMN_ADDEDTIME */) { __builtin_memcpy(ptr, zeros, 16); ptr += 16; }
    if (cmn & 0x40000000 /* ATTR_CMN_DATA_PROTECT_FLAGS */) { *(uint32_t *)ptr = 0; ptr += 4; }

    if (is_dir) {
        if (dir & 0x00000001 /* ATTR_DIR_LINKCOUNT */) {
            if (ptr + 4 > end) { set_errno(22); return -1; }
            *(uint32_t *)ptr = (uint32_t)st->st_nlink;
            ptr += 4;
        }
        if (dir & 0x00000002 /* ATTR_DIR_ENTRYCOUNT */) {
            if (ptr + 4 > end) { set_errno(22); return -1; }
            *(uint32_t *)ptr = 2;
            ptr += 4;
        }
        if (dir & 0x00000004 /* ATTR_DIR_MOUNTSTATUS */) { *(uint32_t *)ptr = 0; ptr += 4; }
        if (dir & 0x00000008 /* ATTR_DIR_ALLOCSIZE */) {
            if (ptr + 8 > end) { set_errno(22); return -1; }
            put_attr_u64(ptr, (uint64_t)st->st_blocks * 512);
            ptr += 8;
        }
        if (dir & 0x00000010 /* ATTR_DIR_IOBLOCKSIZE */) {
            if (ptr + 4 > end) { set_errno(22); return -1; }
            *(uint32_t *)ptr = (uint32_t)st->st_blksize;
            ptr += 4;
        }
        if (dir & 0x00000020 /* ATTR_DIR_DATALENGTH */) { put_attr_u64(ptr, 0); ptr += 8; }
    } else {
        if (file & 0x00000001 /* ATTR_FILE_LINKCOUNT */) {
            if (ptr + 4 > end) { set_errno(22); return -1; }
            *(uint32_t *)ptr = (uint32_t)st->st_nlink;
            ptr += 4;
        }
        if (file & 0x00000002 /* ATTR_FILE_TOTALSIZE */) {
            if (ptr + 8 > end) { set_errno(22); return -1; }
            put_attr_u64(ptr, st->st_size);
            ptr += 8;
        }
        if (file & 0x00000004 /* ATTR_FILE_ALLOCSIZE */) {
            if (ptr + 8 > end) { set_errno(22); return -1; }
            put_attr_u64(ptr, (uint64_t)st->st_blocks * 512);
            ptr += 8;
        }
        if (file & 0x00000008 /* ATTR_FILE_IOBLOCKSIZE */) {
            if (ptr + 4 > end) { set_errno(22); return -1; }
            *(uint32_t *)ptr = (uint32_t)st->st_blksize;
            ptr += 4;
        }
        if (file & 0x00000010 /* ATTR_FILE_CLUMPSIZE */) {
            if (ptr + 4 > end) { set_errno(22); return -1; }
            *(uint32_t *)ptr = (uint32_t)st->st_blksize;
            ptr += 4;
        }
        if (file & 0x00000020 /* ATTR_FILE_DEVTYPE */) {
            if (ptr + 4 > end) { set_errno(22); return -1; }
            *(uint32_t *)ptr = (uint32_t)st->st_rdev;
            ptr += 4;
        }
        if (file & 0x00000200 /* ATTR_FILE_DATALENGTH */) {
            if (ptr + 8 > end) { set_errno(22); return -1; }
            put_attr_u64(ptr, st->st_size);
            ptr += 8;
        }
        if (file & 0x00000400 /* ATTR_FILE_DATAALLOCSIZE */) {
            if (ptr + 8 > end) { set_errno(22); return -1; }
            put_attr_u64(ptr, (uint64_t)st->st_blocks * 512);
            ptr += 8;
        }
        if (file & 0x1000 /* ATTR_FILE_RSRCLENGTH */) { put_attr_u64(ptr, 0); ptr += 8; }
        if (file & 0x2000 /* ATTR_FILE_RSRCALLOCSIZE */) { put_attr_u64(ptr, 0); ptr += 8; }
    }

    /* Extended common attributes follow the file/dir fields. None is
     * advertised; FSOPT_PACK_INVAL_ATTRS still reserves their wire slots.
     * All are eight bytes (including attrreference_t) except the two u32s. */
    if (fixed_layout && ext_attrs) {
        for (uint32_t bit = 4; bit <= 0x1000; bit <<= 1) {
            if (ext_attrs & bit) {
                size_t width = (bit == 0x40 /* REALDEVID */ || bit == 0x1000 /* CLONE_REFCNT */) ? 4 : 8;
                if ((size_t)(end - ptr) < width) { set_errno(22); return -1; }
                for (size_t i = 0; i < width; i++) *ptr++ = 0;
            }
        }
    }

    if (alp->volattr & 0x00020000 /* ATTR_VOL_CAPABILITIES */) {
        if (ptr + 32 > end) { set_errno(22); return -1; }
        uint32_t *caps = (uint32_t *)ptr;
        for (int i = 0; i < 8; i++) caps[i] = 0;
        caps[0] = 0x00000001; /* VOL_CAP_FMT_PERSISTENTOBJECTIDS */
        caps[4] = 0x00000001; /* valid mask */
        ptr += 32;
    }

    size_t fixed_size = ptr - (uint8_t *)fixed;
    size_t size = fixed_size;
    if (name_ref) {
        const char *name = fullpath;
        for (const char *p = fullpath; *p; p++) {
            if (*p == '/' && p[1]) name = p + 1;
        }
        size = append_attr_string(buf, bufsize, size, (uint8_t *)fixed, name_ref, name);
    }
    if (path_ref) size = append_attr_string(buf, bufsize, size, (uint8_t *)fixed, path_ref, fullpath);
    size_t copied = size < bufsize ? size : bufsize;
    *length_ptr = (uint32_t)((options & FSOPT_REPORT_FULLSIZE) ? size : copied);
    __builtin_memcpy(buf, fixed, copied < fixed_size ? copied : fixed_size);
    return 0;
}

static int getattrlist_fd(int fd, const struct darwin_attrlist *attrs, void *buf,
                          size_t bufsize, unsigned long options) {
    struct linux_stat64 st;
    long ret = sys2(SYS_fstat, fd, &st);
    if (ret < 0) { set_errno(linux_to_darwin_errno(ret)); return -1; }
    char fullpath[4096]; /* Linux PATH_MAX, before removing IOSWINE_SYSROOT */
    if (attrs->commonattr & (ATTR_CMN_NAME | ATTR_CMN_FULLPATH)) {
        long len = read_fd_link(fd, fullpath, sizeof(fullpath));
        if (len < 0) { set_errno(linux_to_darwin_errno(len)); return -1; }
        if ((size_t)len == sizeof(fullpath)) { set_errno(63); return -1; } /* ENAMETOOLONG */
        fullpath[len] = '\0';
        if (fullpath[0] != '/') { set_errno(9); return -1; } /* no vnode path, e.g. a socket */
        lsk_path_unmap_inplace(fullpath);
        if ((attrs->commonattr & ATTR_CMN_FULLPATH) && mystrlen(fullpath) >= LSK_PATH_MAX) {
            set_errno(63);
            return -1;
        }
    }
    return pack_attrs(&st, attrs, fullpath, buf, bufsize, options);
}

static int getattrlist_at(int fd, const char *path, const struct darwin_attrlist *attrs,
                          void *buf, size_t bufsize, unsigned long options) {
    if (!path || !attrs) { set_errno(22); return -1; }
    char rbuf[LSK_PATH_MAX];
    path = lsk_path_remap(path, rbuf, sizeof(rbuf));
    if (attrs->commonattr & (ATTR_CMN_NAME | ATTR_CMN_FULLPATH)) {
        /* Pin the same object for stat and its resolved path, without requiring
         * read access or opening a FIFO/device for I/O. */
        int flags = 010000000 | 02000000; /* Linux O_PATH | O_CLOEXEC */
        if (options & 1) flags |= 0100000; /* O_NOFOLLOW on arm64 */
        long opened = sys4(SYS_openat, fd, path, flags, 0);
        if (opened < 0) { set_errno(linux_to_darwin_errno(opened)); return -1; }
        int result = getattrlist_fd((int)opened, attrs, buf, bufsize, options);
        sys1(SYS_close, opened);
        return result;
    }
    struct linux_stat64 st;
    long ret = sys4(SYS_newfstatat, fd, path, &st, (options & 1) ? 0x100 : 0);
    if (ret < 0) { set_errno(linux_to_darwin_errno(ret)); return -1; }
    return pack_attrs(&st, attrs, NULL, buf, bufsize, options);
}

int lsk_getattrlist(const char *path, void *attrList, void *attrBuf, size_t attrBufSize, unsigned int options) __asm__("_getattrlist");
int lsk_getattrlist_m(const char *path, void *attrList, void *attrBuf, size_t attrBufSize, unsigned int options) __asm__("___getattrlist");
int lsk_getattrlist(const char *path, void *attrList, void *attrBuf, size_t attrBufSize, unsigned int options) {
    return getattrlist_at(AT_FDCWD, path, attrList, attrBuf, attrBufSize, options);
}

int lsk_getattrlist_m(const char *path, void *attrList, void *attrBuf, size_t attrBufSize, unsigned int options) {
    return lsk_getattrlist(path, attrList, attrBuf, attrBufSize, options);
}

int lsk_fgetattrlist(int fd, void *attrList, void *attrBuf, size_t attrBufSize, unsigned int options) __asm__("_fgetattrlist");
int lsk_fgetattrlist(int fd, void *attrList, void *attrBuf, size_t attrBufSize, unsigned int options) {
    if (!attrList) {
        set_errno(22);
        return -1;
    }
    return getattrlist_fd(fd, attrList, attrBuf, attrBufSize, options);
}

int lsk_getattrlistat(int fd, const char *path, void *attrList, void *attrBuf, size_t attrBufSize, unsigned long options) __asm__("_getattrlistat");
int lsk_getattrlistat(int fd, const char *path, void *attrList, void *attrBuf, size_t attrBufSize, unsigned long options) {
    return getattrlist_at(translate_at_fd(fd), path, attrList, attrBuf, attrBufSize, options);
}

int lsk_getattrlistbulk(int dirfd, void *attrList, void *attrBuf, size_t attrBufSize, uint64_t options) __asm__("_getattrlistbulk");
int lsk_getattrlistbulk(int dirfd, void *attrList, void *attrBuf, size_t attrBufSize, uint64_t options) {
    /* Minimal: ATTR_CMN_RETURNED_ATTRS (0x80000000), ATTR_CMN_NAME (0x1), ATTR_CMN_OBJTYPE (0x8). Other requested
     * attributes are not filled and not reported in the returned set (callers check it). CoreFoundation's
     * directory iteration (CFBundle Info.plist lookup) uses this; ENOTSUP made bundles look empty. */
    (void)options;
    const uint32_t *al = (const uint32_t *)attrList; /* bitmapcount(u16) reserved(u16) commonattr volattr dirattr fileattr forkattr */
    uint32_t want = al ? al[1] : 0;
    int want_ret = (want & 0x80000000u) != 0, want_name = (want & 0x1u) != 0, want_type = (want & 0x8u) != 0;
    uint8_t dbuf[2048];
    uint8_t *out = (uint8_t *)attrBuf;
    size_t used = 0;
    int count = 0;
    for (;;) {
        long n = sys3(SYS_getdents64, dirfd, (long)dbuf, sizeof(dbuf));
        if (n < 0) { if (count) break; set_errno(linux_to_darwin_errno(n)); return -1; }
        if (n == 0) break;
        long off = 0;
        int64_t last_ok_off = -1;
        int full = 0;
        while (off < n) {
            uint8_t *d = dbuf + off;
            int64_t d_off = *(int64_t *)(d + 8);
            uint16_t reclen = *(uint16_t *)(d + 16);
            uint8_t dtype = d[18];
            const char *name = (const char *)(d + 19);
            off += reclen;
            if (name[0] == '.' && (name[1] == 0 || (name[1] == '.' && name[2] == 0))) { last_ok_off = d_off; continue; }
            size_t nlen = 0; while (name[nlen]) nlen++;
            size_t fixed = 4 + (want_ret ? 20 : 0) + (want_name ? 8 : 0) + (want_type ? 4 : 0);
            size_t entry = fixed + (want_name ? nlen + 1 : 0);
            entry = (entry + 7) & ~(size_t)7;
            if (used + entry > attrBufSize) { full = 1; break; }
            uint8_t *e = out + used;
            for (size_t k = 0; k < entry; k++) e[k] = 0;
            *(uint32_t *)e = (uint32_t)entry;
            uint8_t *q = e + 4;
            if (want_ret) {
                uint32_t *rs = (uint32_t *)q;
                rs[0] = (want_name ? 0x1u : 0) | (want_type ? 0x8u : 0) | 0x80000000u;
                q += 20;
            }
            if (want_name) {
                int32_t *ref = (int32_t *)q;
                ref[0] = (int32_t)((e + fixed) - q); /* attr_dataoffset relative to the attrreference */
                ref[1] = (int32_t)(nlen + 1);
                for (size_t k = 0; k <= nlen; k++) e[fixed + k] = (uint8_t)name[k];
                q += 8;
            }
            if (want_type) {
                uint32_t vt = (dtype == 4) ? 2 : (dtype == 10) ? 5 : 1; /* DT_DIR->VDIR, DT_LNK->VLNK, else VREG */
                *(uint32_t *)q = vt;
                q += 4;
            }
            used += entry;
            count++;
            last_ok_off = d_off;
        }
        if (full) {
            if (last_ok_off >= 0) sys3(SYS_lseek, dirfd, last_ok_off, 0);
            if (count == 0) { set_errno(22); return -1; }
            break;
        }
        if (count) break; /* return what we have; the caller calls again */
    }
    return count;
}

int lsk_setattrlist(const char *path, void *attrList, void *attrBuf, size_t attrBufSize, unsigned int options) __asm__("_setattrlist");
/* Paths are remapped like open(); only a genuinely missing target fails.
 * NSFileManager sets NSFileProtectionKey here (WebKit ContentRuleLists). */
static int setattrlist_at(int fd, const char *path, const struct darwin_attrlist *attrs,
                          const void *buf, size_t bufsize, unsigned long options) {
    if (!path || !attrs) { set_errno(22); return -1; }
    char rbuf[LSK_PATH_MAX];
    path = lsk_path_remap(path, rbuf, sizeof(rbuf));
    struct linux_stat64 st;
    int nofollow = (options & 1) != 0;
    long ret = sys4(SYS_newfstatat, fd, path, &st, nofollow ? 0x100 : 0);
    if (ret < 0) { set_errno(linux_to_darwin_errno(ret)); return -1; }
    if (attrs->commonattr == 0x40000000 /* only ATTR_CMN_DATA_PROTECT_FLAGS */ &&
        buf && bufsize >= 4 && (fd == AT_FDCWD || path[0] == '/')) {
        unsigned type = st.st_mode & 0170000;
        int value;
        __builtin_memcpy(&value, buf, sizeof(value));
        int min_class = type == 0040000 ? 0 : 1;
        if ((type != 0100000 && type != 0040000) || value < min_class || value > 7) {
            set_errno(22);
            return -1;
        }
        /* Best effort: filesystems without user xattrs still accept the class. */
        sys5(nofollow ? SYS_lsetxattr : SYS_setxattr, path, "user.ioswine.protectionclass",
             &value, sizeof(value), 0);
    }
    return 0;
}

int lsk_setattrlist(const char *path, void *attrList, void *attrBuf, size_t attrBufSize, unsigned int options) {
    return setattrlist_at(AT_FDCWD, path, attrList, attrBuf, attrBufSize, options);
}

int lsk_setattrlist_m(const char *path, void *attrList, void *attrBuf, size_t attrBufSize, unsigned int options) __asm__("___setattrlist");
int lsk_setattrlist_m(const char *path, void *attrList, void *attrBuf, size_t attrBufSize, unsigned int options) {
    return lsk_setattrlist(path, attrList, attrBuf, attrBufSize, options);
}

int lsk_fsetattrlist(int fd, void *attrList, void *attrBuf, size_t attrBufSize, unsigned int options) __asm__("_fsetattrlist");
int lsk_fsetattrlist(int fd, void *attrList, void *attrBuf, size_t attrBufSize, unsigned int options) {
    (void)fd; (void)attrList; (void)attrBuf; (void)attrBufSize; (void)options;
    return 0;
}

int lsk_setattrlistat(int fd, const char *path, void *attrList, void *attrBuf, size_t attrBufSize, unsigned int options) __asm__("_setattrlistat");
int lsk_setattrlistat(int fd, const char *path, void *attrList, void *attrBuf, size_t attrBufSize, unsigned int options) {
    return setattrlist_at(translate_at_fd(fd), path, attrList, attrBuf, attrBufSize, options);
}

/* ---------- access / readlink / pathconf ---------- */

int lsk_access(const char *path, int mode) __asm__("_access");
int lsk_access(const char *path, int mode) {
    char rbuf[LSK_PATH_MAX];
    path = lsk_path_remap(path, rbuf, sizeof(rbuf));
    long ret = sys3(SYS_faccessat, AT_FDCWD, (long)path, mode);
    if (ret < 0) {
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    return 0;
}

int lsk_faccessat(int fd, const char *path, int mode, int flag) __asm__("_faccessat");
int lsk_faccessat(int fd, const char *path, int mode, int flag) {
    char rbuf[LSK_PATH_MAX];
    path = lsk_path_remap(path, rbuf, sizeof(rbuf));
    long ret = sys4(SYS_faccessat, translate_at_fd(fd), (long)path, mode, translate_at_flags(flag));
    if (ret < 0) {
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    return 0;
}

int lsk_accessx_np(const void *desc, int count, int *acls, uint32_t flags) __asm__("_accessx_np");
int lsk_accessx_np(const void *desc, int count, int *acls, uint32_t flags) {
    (void)desc; (void)count; (void)acls; (void)flags;
    return 0;
}

int lsk_access_extended(const void *desc, int count, int *acls, uint32_t flags) __asm__("___access_extended");
int lsk_access_extended(const void *desc, int count, int *acls, uint32_t flags) {
    return lsk_accessx_np(desc, count, acls, flags);
}

ssize_t lsk_readlinkat(int fd, const char *path, char *buf, size_t bufsiz) __asm__("_readlinkat");
ssize_t lsk_readlinkat(int fd, const char *path, char *buf, size_t bufsiz) {
    char rbuf[LSK_PATH_MAX];
    if (path && path[0] == '/') fd = DARWIN_AT_FDCWD;
    path = lsk_path_remap(path, rbuf, sizeof(rbuf));
    /* Absolute targets are stored remapped so Linux can follow the link.
     * Unmap the whole value before truncating to the caller's capacity. */
    char target[4096 + 1];
    long ret = bufsiz ? sys4(SYS_readlinkat, translate_at_fd(fd), path, target, sizeof(target)-1) : -22;
    if (ret >= 0) {
        target[ret] = 0;
        char *value = target;
        extern const char *lsk_getenv(const char *);
        const char *root = lsk_getenv("IOSWINE_SYSROOT");
        if (root && *root && *root != '/' && target[0] == '/') {
            long cwd = sys2(SYS_getcwd, rbuf, sizeof(rbuf));
            if (cwd > 0 && cwd <= ret && target[cwd-1] == '/') {
                long i = 0;
                while (i < cwd-1 && target[i] == rbuf[i]) i++;
                if (i == cwd-1 && target[cwd] != '/') {
                    lsk_path_unmap_inplace(target + cwd);
                    if (target[cwd] == '/') value = target + cwd;
                }
            }
        }
        lsk_path_unmap_inplace(target);
        size_t n = mystrlen(value);
        if (n > bufsiz) n = bufsiz;
        ret = lsk_copy_bytes(buf, value, n) < 0 ? -14 : (long)n;
    }
    if (ret < 0) {
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    return ret;
}

ssize_t lsk_readlink(const char *path, char *buf, size_t bufsiz) __asm__("_readlink");
ssize_t lsk_readlink(const char *path, char *buf, size_t bufsiz) {
    return lsk_readlinkat(DARWIN_AT_FDCWD, path, buf, bufsiz);
}

ssize_t lsk_freadlink(int fd, char *buf, size_t bufsiz) __asm__("_freadlink");
ssize_t lsk_freadlink(int fd, char *buf, size_t bufsiz) {
    (void)fd; (void)buf; (void)bufsiz;
    set_errno(22); /* EINVAL */
    return -1;
}

long lsk_pathconf(const char *path, int name) __asm__("_pathconf");
long lsk_pathconf(const char *path, int name) {
    (void)path;
    if (name == 4 /* _PC_NAME_MAX */) return 255;
    if (name == 5 /* _PC_PATH_MAX */) return 1024;
    if (name == 6 /* _PC_PIPE_BUF */) return 512;
    return 1024;
}

long lsk_fpathconf(int fd, int name) __asm__("_fpathconf");
long lsk_fpathconf(int fd, int name) {
    (void)fd;
    if (name == 4 /* _PC_NAME_MAX */) return 255;
    if (name == 5 /* _PC_PATH_MAX */) return 1024;
    if (name == 6 /* _PC_PIPE_BUF */) return 512;
    return 1024;
}

/* ---------- Process Identity & Misc ---------- */

int lsk_getpid(void) __asm__("_getpid");
int lsk_getpid(void) {
    return (int)sys0(SYS_getpid);
}

int lsk_getpid_m(void) __asm__("___getpid");
int lsk_getpid_m(void) {
    return lsk_getpid();
}

uint64_t lsk_gettid_m(void) __asm__("___gettid");
uint64_t lsk_gettid_m(void) {
    return sys0(SYS_gettid);
}

int lsk_getppid(void) __asm__("_getppid");
int lsk_getppid(void) {
    return (int)sys0(SYS_getppid);
}

uint32_t lsk_getuid(void) __asm__("_getuid");
uint32_t lsk_getuid(void) {
    return (uint32_t)sys0(SYS_getuid);
}

uint32_t lsk_geteuid(void) __asm__("_geteuid");
uint32_t lsk_geteuid(void) {
    return (uint32_t)sys0(SYS_geteuid);
}

uint32_t lsk_getgid(void) __asm__("_getgid");
uint32_t lsk_getgid(void) {
    return (uint32_t)sys0(SYS_getgid);
}

uint32_t lsk_getegid(void) __asm__("_getegid");
uint32_t lsk_getegid(void) {
    return (uint32_t)sys0(SYS_getegid);
}

static int chown_result(long rc, uint32_t uid, uint32_t gid) {
    if (rc == 0) return 0;
    /* Android shell may not set ownership even back to its own uid/gid. */
    if (rc == -1 && lsk_geteuid() == 2000 && (uid == UINT32_MAX || uid == 2000) &&
        (gid == UINT32_MAX || gid == lsk_getegid())) return 0;
    set_errno(linux_to_darwin_errno(rc));
    return -1;
}

static int chown_path(const char *path, uint32_t uid, uint32_t gid, int flags) {
    char mapped[LSK_PATH_MAX];
    path = lsk_path_remap(path, mapped, sizeof(mapped));
    return chown_result(sys5(SYS_fchownat, AT_FDCWD, path, uid, gid, flags), uid, gid);
}

int lsk_chown(const char *path, uint32_t uid, uint32_t gid) __asm__("_chown");
int lsk_chown(const char *path, uint32_t uid, uint32_t gid) {
    return chown_path(path, uid, gid, 0);
}

int lsk_lchown(const char *path, uint32_t uid, uint32_t gid) __asm__("_lchown");
int lsk_lchown(const char *path, uint32_t uid, uint32_t gid) {
    return chown_path(path, uid, gid, 0x100 /* AT_SYMLINK_NOFOLLOW */);
}

int lsk_lchown_m(const char *path, uint32_t uid, uint32_t gid) __asm__("___lchown");
int lsk_lchown_m(const char *path, uint32_t uid, uint32_t gid) {
    return lsk_lchown(path, uid, gid);
}

int lsk_fchown(int fd, uint32_t uid, uint32_t gid) __asm__("_fchown");
int lsk_fchown(int fd, uint32_t uid, uint32_t gid) {
    return chown_result(sys3(SYS_fchown, fd, uid, gid), uid, gid);
}

int lsk_csr_check(uint32_t mask) __asm__("_csr_check");
int lsk_csr_check(uint32_t mask) {
    /* XNU kern_csr.c: (active_config & mask) == mask, no SIP exceptions. */
    if (!mask) return 0;
    set_errno(1); /* EPERM */
    return -1;
}

uint64_t lsk_get_cpu_capabilities(void) __asm__("__get_cpu_capabilities");
uint64_t lsk_get_cpu_capabilities(void) {
    return *(const volatile uint64_t *)0xfffffc010ULL; /* _COMM_PAGE_CPU_CAPABILITIES64 */
}

int lsk_issetugid(void) __asm__("_issetugid");
int lsk_issetugid(void) {
    return 0;
}

int lsk_getentropy(void *buf, size_t buflen) __asm__("_getentropy");
int lsk_getentropy(void *buf, size_t buflen) {
    long ret = sys3(SYS_getrandom, (long)buf, buflen, 0);
    if (ret < 0) {
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    return 0;
}

int lsk_poll(void *fds, uint32_t nfds, int timeout) __asm__("_poll");
int lsk_poll(void *fds, uint32_t nfds, int timeout) {
    struct {
        long tv_sec;
        long tv_nsec;
    } ts;
    if (timeout >= 0) {
        ts.tv_sec = timeout / 1000;
        ts.tv_nsec = (timeout % 1000) * 1000000;
    }
    /* Linux ppoll writes the remaining time back into ts, so a restart
     * after a park signal (EINTR, invisible on XNU) keeps the deadline. */
    long ret;
    do {
        ret = sys4(SYS_ppoll, (long)fds, nfds, timeout >= 0 ? (long)&ts : 0, 0);
    } while (ret == -4 /* EINTR */);
    if (ret < 0) {
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    return (int)ret;
}

int lsk_poll_nocancel(void *fds, uint32_t nfds, int timeout) __asm__("_poll$NOCANCEL");
int lsk_poll_nocancel(void *fds, uint32_t nfds, int timeout) {
    return lsk_poll(fds, nfds, timeout);
}

extern int lsd_csops_self(int pid, uint32_t ops, void *useraddr, size_t usersize,
                          const void *token, int *err_out);

static int lsk_csops_common(int pid, uint32_t ops, void *useraddr, size_t usersize, const void *token) {
    int err = 0;
    if (lsd_csops_self(pid, ops, useraddr, usersize, token, &err) ||
        webkit_relay_csops(pid, ops, useraddr, usersize, token, &err)) {
        if (err) {
            set_errno(err);
            return -1;
        }
        return 0;
    }
    if (useraddr && usersize > 0) {
        for (size_t i = 0; i < usersize; i++) ((char *)useraddr)[i] = 0;
    }
    return 0;
}

int lsk_csops(int pid, uint32_t ops, void *useraddr, size_t usersize) __asm__("_csops");
int lsk_csops(int pid, uint32_t ops, void *useraddr, size_t usersize) {
    return lsk_csops_common(pid, ops, useraddr, usersize, NULL);
}

int lsk_csops_audittoken(int pid, uint32_t ops, void *useraddr, size_t usersize, void *token) __asm__("_csops_audittoken");
int lsk_csops_audittoken(int pid, uint32_t ops, void *useraddr, size_t usersize, void *token) {
    return lsk_csops_common(pid, ops, useraddr, usersize, token);
}

int lsk_proc_info(int callnum, int pid, int flavor, uint64_t arg, void *buffer, int buffersize) __asm__("_proc_info");
int lsk_proc_info(int callnum, int pid, int flavor, uint64_t arg, void *buffer, int buffersize) {
    (void)callnum;
    (void)pid;
    (void)flavor;
    (void)arg;
    (void)buffer;
    (void)buffersize;
    return 0;
}

int lsk_proc_info_m(int callnum, int pid, int flavor, uint64_t arg, void *buffer, int buffersize) __asm__("___proc_info");
int lsk_proc_info_m(int callnum, int pid, int flavor, uint64_t arg, void *buffer, int buffersize) {
    return lsk_proc_info(callnum, pid, flavor, arg, buffer, buffersize);
}

int lsk_proc_pidinfo(int pid, int flavor, uint64_t arg, void *buffer, int buffersize) __asm__("_proc_pidinfo");
int lsk_proc_pidinfo(int pid, int flavor, uint64_t arg, void *buffer, int buffersize) {
    if (flavor == 17) { /* PROC_PIDUNIQIDENTIFIERINFO */
        if (!buffer || buffersize < 56) return 0;
        char *b = (char *)buffer;
        for (int i = 0; i < 56; i++) b[i] = 0;
        uint64_t *p_uniqueid = (uint64_t *)(b + 16);
        *p_uniqueid = (uint64_t)sys0(SYS_getpid);
        uint64_t *p_puniqueid = (uint64_t *)(b + 24);
        *p_puniqueid = 1;
        int32_t *p_idversion = (int32_t *)(b + 32);
        *p_idversion = 1;
        return 56;
    }
    return lsk_proc_info(0, pid, flavor, arg, buffer, buffersize);
}

int lsk_proc_pidpath(int pid, void *buffer, uint32_t buffersize) __asm__("_proc_pidpath");
int lsk_proc_pidpath(int pid, void *buffer, uint32_t buffersize) {
    if (!buffer || buffersize == 0) return 0;
#ifdef __arm64e__
    if (pid == sys0(SYS_getpid)) {
        /* /proc/self/exe names the ELF loader and need not be mounted in a
         * chroot. dyld owns the absolute path of the guest executable. */
        void **apis = *(void **volatile *)0x1ec954040ull;
        if (apis) {
            void **vt = ptrauth_auth_data(*apis, ptrauth_key_asda, ptrauth_blend_discriminator(apis, 0x63fa));
            typedef int (*path_fn)(void *, char *, uint32_t *);
            path_fn path = ptrauth_auth_function((path_fn)vt[10], ptrauth_key_asia,
                                                 ptrauth_blend_discriminator(vt + 10, 0xeb25));
            char exe[4096];
            uint32_t size = sizeof(exe);
            if (path(apis, exe, &size) == 0) {
                size_t n = mystrlen(exe);
                if (n >= buffersize) n = buffersize - 1;
                if (!lsk_copy_bytes(buffer, exe, n) && !lsk_copy_bytes((char *)buffer + n, "", 1))
                    return (int)n;
                set_errno(14);
                return 0;
            }
        }
    }
#else
    (void)pid;
#endif
    long ret = sys4(SYS_readlinkat, AT_FDCWD, (long)"/proc/self/exe", (long)buffer, buffersize - 1);
    if (ret < 0) {
        ((char *)buffer)[0] = '\0';
        return 0;
    }
    ((char *)buffer)[ret] = '\0';
    return (int)ret;
}

int lsk_proc_pidpath_audittoken(const void *token, void *buffer, uint32_t size) __asm__("_proc_pidpath_audittoken");
int lsk_proc_pidpath_audittoken(const void *token, void *buffer, uint32_t size) {
    uint32_t audit[8];
    if (size < 1024 || size > 4096) {
        set_errno(size < 1024 ? 12 : 84); /* ENOMEM / EOVERFLOW on 23G90 */
        return 0;
    }
    if (!buffer || lsk_copy_bytes(audit, token, sizeof(audit)) < 0) {
        set_errno(14);
        return 0;
    }
    if (audit[5] != (uint32_t)sys0(SYS_getpid)) {
        set_errno(3); /* ESRCH */
        return 0;
    }
    return lsk_proc_pidpath((int)audit[5], buffer, size);
}

int lsk_proc_setthread_cpupercent(unsigned percent, unsigned interval) __asm__("_proc_setthread_cpupercent");
int lsk_proc_setthread_cpupercent(unsigned percent, unsigned interval) {
    (void)percent;
    (void)interval;
    return 0;
}

int lsk_getdirentries64(int fd, void *buf, size_t bufsize, int64_t *basep) __asm__("___getdirentries64");
int lsk_getdirentries64(int fd, void *buf, size_t bufsize, int64_t *basep) {
    /* Convert Linux dirent64 {ino u64, off s64, reclen u16, type u8, name} to Darwin struct dirent
     * (64-bit inode): {d_ino u64, d_seekoff u64, d_reclen u16, d_namlen u16, d_type u8, d_name[]},
     * records 8-byte aligned. Darwin records are 2 bytes longer, so read into a smaller temp buffer. */
    uint8_t tmp[4096];
    size_t cap = bufsize < sizeof(tmp) ? bufsize : sizeof(tmp);
    if (cap > 64) cap -= cap / 8; /* headroom for the larger Darwin records */
    long ret = sys3(SYS_getdents64, fd, (long)tmp, cap);
    if (ret < 0) {
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    uint8_t *out = (uint8_t *)buf;
    size_t used = 0;
    long off = 0;
    int64_t last_off = 0;
    while (off < ret) {
        uint8_t *d = tmp + off;
        uint64_t ino = *(uint64_t *)d;
        int64_t doff = *(int64_t *)(d + 8);
        uint16_t lrec = *(uint16_t *)(d + 16);
        uint8_t type = d[18];
        const char *name = (const char *)(d + 19);
        size_t nlen = 0; while (name[nlen]) nlen++;
        size_t rec = (21 + nlen + 1 + 7) & ~(size_t)7;
        if (used + rec > bufsize) { sys3(SYS_lseek, fd, last_off, 0); break; }
        uint8_t *o = out + used;
        for (size_t k = 0; k < rec; k++) o[k] = 0;
        *(uint64_t *)o = ino;
        *(uint64_t *)(o + 8) = (uint64_t)doff;
        *(uint16_t *)(o + 16) = (uint16_t)rec;
        *(uint16_t *)(o + 18) = (uint16_t)nlen;
        o[20] = type; /* DT_* values are the same on Linux and Darwin */
        for (size_t k = 0; k < nlen; k++) o[21 + k] = (uint8_t)name[k];
        used += rec;
        last_off = doff;
        off += lrec;
    }
    if (basep) *basep = last_off;
    return (int)used;
}

/* kdebug traces (no-op) */
int lsk_kdebug_trace(uint32_t code, uint64_t arg1, uint64_t arg2, uint64_t arg3, uint64_t arg4) __asm__("_kdebug_trace");
int lsk_kdebug_trace(uint32_t code, uint64_t arg1, uint64_t arg2, uint64_t arg3, uint64_t arg4) {
    (void)code; (void)arg1; (void)arg2; (void)arg3; (void)arg4;
    return 0;
}

int lsk_kdebug_trace_m(uint32_t code, uint64_t arg1, uint64_t arg2, uint64_t arg3, uint64_t arg4) __asm__("___kdebug_trace");
int lsk_kdebug_trace_m(uint32_t code, uint64_t arg1, uint64_t arg2, uint64_t arg3, uint64_t arg4) {
    return 0;
}

int lsk_kdebug_trace64(uint32_t code, uint64_t arg1, uint64_t arg2, uint64_t arg3, uint64_t arg4) __asm__("_kdebug_trace64");
int lsk_kdebug_trace64(uint32_t code, uint64_t arg1, uint64_t arg2, uint64_t arg3, uint64_t arg4) {
    (void)code; (void)arg1; (void)arg2; (void)arg3; (void)arg4;
    return 0;
}

int lsk_kdebug_trace64_m(uint32_t code, uint64_t arg1, uint64_t arg2, uint64_t arg3, uint64_t arg4) __asm__("___kdebug_trace64");
int lsk_kdebug_trace64_m(uint32_t code, uint64_t arg1, uint64_t arg2, uint64_t arg3, uint64_t arg4) {
    return 0;
}

int lsk_kdebug_trace_string(uint32_t code, uint64_t str_id, const char *str) __asm__("_kdebug_trace_string");
int lsk_kdebug_trace_string(uint32_t code, uint64_t str_id, const char *str) {
    (void)code; (void)str_id; (void)str;
    return 0;
}

int lsk_kdebug_trace_string_m(uint32_t code, uint64_t str_id, const char *str) __asm__("___kdebug_trace_string");
int lsk_kdebug_trace_string_m(uint32_t code, uint64_t str_id, const char *str) {
    return 0;
}

int lsk_kdebug_typefilter(void *addr, size_t size) __asm__("_kdebug_typefilter");
int lsk_kdebug_typefilter(void *addr, size_t size) {
    (void)addr; (void)size;
    return 0;
}

int lsk_kdebug_typefilter_m(void *addr, size_t size) __asm__("___kdebug_typefilter");
int lsk_kdebug_typefilter_m(void *addr, size_t size) {
    return 0;
}

uint32_t lsk_kdebug_is_enabled(uint32_t debugid) __asm__("_kdebug_is_enabled");
uint32_t lsk_kdebug_is_enabled(uint32_t debugid) {
    (void)debugid;
    return 0;
}

int lsk_kdebug_signpost(uint32_t code, uintptr_t arg1, uintptr_t arg2, uintptr_t arg3, uintptr_t arg4) __asm__("_kdebug_signpost");
int lsk_kdebug_signpost(uint32_t code, uintptr_t arg1, uintptr_t arg2, uintptr_t arg3, uintptr_t arg4) {
    (void)code; (void)arg1; (void)arg2; (void)arg3; (void)arg4;
    return 0;
}

int lsk_kdebug_signpost_start(uint32_t code, uintptr_t arg1, uintptr_t arg2, uintptr_t arg3, uintptr_t arg4) __asm__("_kdebug_signpost_start");
int lsk_kdebug_signpost_start(uint32_t code, uintptr_t arg1, uintptr_t arg2, uintptr_t arg3, uintptr_t arg4) {
    (void)code; (void)arg1; (void)arg2; (void)arg3; (void)arg4;
    return 0;
}

int lsk_kdebug_signpost_end(uint32_t code, uintptr_t arg1, uintptr_t arg2, uintptr_t arg3, uintptr_t arg4) __asm__("_kdebug_signpost_end");
int lsk_kdebug_signpost_end(uint32_t code, uintptr_t arg1, uintptr_t arg2, uintptr_t arg3, uintptr_t arg4) {
    (void)code; (void)arg1; (void)arg2; (void)arg3; (void)arg4;
    return 0;
}

int lsk_kdebug_using_continuous_time(void) __asm__("_kdebug_using_continuous_time");
int lsk_kdebug_using_continuous_time(void) {
    return 0;
}

uint64_t lsk_kdebug_timestamp(void) __asm__("_kdebug_timestamp");
uint64_t lsk_kdebug_timestamp(void) {
    uint64_t val;
    __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(val));
    return val;
}

uint64_t lsk_kdebug_timestamp_from_absolute(uint64_t abs) __asm__("_kdebug_timestamp_from_absolute");
uint64_t lsk_kdebug_timestamp_from_absolute(uint64_t abs) {
    return abs;
}

uint64_t lsk_kdebug_timestamp_from_continuous(uint64_t cont) __asm__("_kdebug_timestamp_from_continuous");
uint64_t lsk_kdebug_timestamp_from_continuous(uint64_t cont) {
    return cont;
}

/* Termination */
void lsk_abort_with_payload(uint32_t reason_namespace, uint64_t reason_code, void *payload,
                            uint32_t payload_size, const char *reason_string, uint64_t reason_flags) __asm__("_abort_with_payload");
void lsk_abort_with_payload(uint32_t reason_namespace, uint64_t reason_code, void *payload,
                            uint32_t payload_size, const char *reason_string, uint64_t reason_flags) {
    (void)reason_namespace; (void)reason_code; (void)payload; (void)payload_size; (void)reason_flags;
    static const char msg[] = "[lsk] abort_with_payload: ";
    iosw_gap_exit_flush();
    sys_write(2, msg, sizeof(msg) - 1);
    if (reason_string) {
        sys_write(2, reason_string, mystrlen(reason_string));
    }
    sys_write(2, "\n", 1);
    sys_exit_group(134);
    while (1) {}
}

void lsk_abort_with_payload_m(uint32_t reason_namespace, uint64_t reason_code, void *payload,
                              uint32_t payload_size, const char *reason_string, uint64_t reason_flags) __asm__("___abort_with_payload");
void lsk_abort_with_payload_m(uint32_t reason_namespace, uint64_t reason_code, void *payload,
                              uint32_t payload_size, const char *reason_string, uint64_t reason_flags) {
    lsk_abort_with_payload(reason_namespace, reason_code, payload, payload_size, reason_string, reason_flags);
}

void lsk_abort_with_reason(uint32_t reason_namespace, uint64_t reason_code, const char *reason_string, uint64_t reason_flags) __asm__("_abort_with_reason");
void lsk_abort_with_reason(uint32_t reason_namespace, uint64_t reason_code, const char *reason_string, uint64_t reason_flags) {
    lsk_abort_with_payload(reason_namespace, reason_code, 0, 0, reason_string, reason_flags);
}

void lsk_terminate_with_payload(int pid, uint32_t reason_namespace, uint64_t reason_code,
                                void *payload, uint32_t payload_size, const char *reason_string, uint64_t reason_flags) __asm__("_terminate_with_payload");
void lsk_terminate_with_payload(int pid, uint32_t reason_namespace, uint64_t reason_code,
                                void *payload, uint32_t payload_size, const char *reason_string, uint64_t reason_flags) {
    (void)pid;
    lsk_abort_with_payload(reason_namespace, reason_code, payload, payload_size, reason_string, reason_flags);
}

void lsk_terminate_with_payload_m(int pid, uint32_t reason_namespace, uint64_t reason_code,
                                  void *payload, uint32_t payload_size, const char *reason_string, uint64_t reason_flags) __asm__("___terminate_with_payload");
void lsk_terminate_with_payload_m(int pid, uint32_t reason_namespace, uint64_t reason_code,
                                  void *payload, uint32_t payload_size, const char *reason_string, uint64_t reason_flags) {
    (void)pid;
    lsk_abort_with_payload(reason_namespace, reason_code, payload, payload_size, reason_string, reason_flags);
}

void lsk_os_fault_with_payload(uint32_t reason_namespace, uint64_t reason_code, void *payload,
                               uint32_t payload_size, const char *reason_string, uint64_t reason_flags) __asm__("_os_fault_with_payload");
void lsk_os_fault_with_payload(uint32_t reason_namespace, uint64_t reason_code, void *payload,
                               uint32_t payload_size, const char *reason_string, uint64_t reason_flags) {
    lsk_abort_with_payload(reason_namespace, reason_code, payload, payload_size, reason_string, reason_flags);
}

extern const char *lsk_getenv(const char *);

static void exit_trace_hex(uint64_t v) {
    char b[18] = {'0', 'x'};
    for (int i = 0; i < 16; ++i) b[2 + i] = "0123456789abcdef"[(v >> (60 - 4 * i)) & 15];
    sys_write(2, b, sizeof(b));
}

static uint64_t exit_trace_strip(uint64_t pc) {
#if defined(__aarch64__)
    __asm__ volatile("xpaci %0" : "+r"(pc));
#endif
    return pc;
}

/* IOSWINE_WEBKIT_REPLY_TRACE=1 in an exec'd WebKit helper only: every
 * process exit (WTF::terminateProcess, xpc_transaction_exit_clean, libc
 * exit) prints its unslid 23G90 caller chain before exit_group. */
static void webkit_exit_trace(const char *entry, int status, uint64_t *fp) {
    const char *child = lsk_getenv("IOSWINE_WEBKIT_CHILD_FD"), *trace = lsk_getenv("IOSWINE_WEBKIT_REPLY_TRACE");
    if (!child || child[0] != '3' || child[1] || !trace || trace[0] != '1' || trace[1]) return;
    sys_write(2, "[webkit] helper exit via ", 25);
    sys_write(2, entry, mystrlen(entry));
    sys_write(2, " status=", 8);
    exit_trace_hex((uint32_t)status);
    sys_write(2, " pid=", 5);
    exit_trace_hex((uint64_t)sys0(SYS_getpid));
    sys_write(2, " tid=", 5);
    exit_trace_hex((uint64_t)sys0(SYS_gettid));
    sys_write(2, "\n", 1);
    for (int i = 0; i < 24 && fp; ++i) {
        sys_write(2, "[webkit] exit frame lr=", 23);
        exit_trace_hex(exit_trace_strip(fp[1]));
        sys_write(2, "\n", 1);
        uint64_t next = fp[0];
        if (next <= (uint64_t)fp || next - (uint64_t)fp > (8u << 20) || (next & 7)) break;
        fp = (uint64_t *)next;
    }
}

void lsk_exit(int status) __asm__("_exit");
void lsk_exit(int status) {
    webkit_exit_trace("_exit", status, __builtin_frame_address(0));
    iosw_gap_exit_flush();
    sys_exit_group(status);
}

void lsk_exit_c(int status) __asm__("___exit");
void lsk_exit_c(int status) {
    webkit_exit_trace("___exit", status, __builtin_frame_address(0));
    iosw_gap_exit_flush();
    sys_exit_group(status);
}

void lsk_exit_2(int status) __asm__("__exit");
void lsk_exit_2(int status) {
    webkit_exit_trace("__exit", status, __builtin_frame_address(0));
    iosw_gap_exit_flush();
    sys_exit_group(status);
}

int lsk_kill(int pid, int sig) __asm__("_kill");
int lsk_kill(int pid, int sig) {
    /* Darwin and Linux signal numbers differ above 9 (Darwin SIGCONT 19 is
     * Linux SIGSTOP, SIGCHLD 20 is SIGTSTP, SIGUSR1 30 is SIGPWR...). */
    static const uint8_t d2l[32] = {
        0, 1, 2, 3, 4, 5, 6, 0 /*EMT*/, 8, 9, 7 /*BUS*/, 11, 31 /*SYS*/, 13, 14, 15,
        23 /*URG*/, 19 /*STOP*/, 20 /*TSTP*/, 18 /*CONT*/, 17 /*CHLD*/, 21, 22, 29 /*IO*/,
        24, 25, 26, 27, 28 /*WINCH*/, 0 /*INFO*/, 10 /*USR1*/, 12 /*USR2*/ };
    if (sig < 0 || sig >= 32) {
        set_errno(22 /* EINVAL */);
        return -1;
    }
    /* EMT/INFO have no Linux equivalent; their default action is to be
     * ignored on Darwin, so send only the existence/permission probe. */
    long ret = sys2(SYS_kill, pid, d2l[sig]);
    if (ret < 0) {
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    return 0;
}

int lsk_kill_c(int pid, int sig) __asm__("___kill");
int lsk_kill_c(int pid, int sig) {
    return lsk_kill(pid, sig);
}

/* No debugger can attach to the guest, so PT_DENY_ATTACH (31), the
 * anti-debug call of App Store SDKs, succeeds. Other requests are what
 * the app sandbox gives a third-party process: EPERM. */
int lsk_ptrace(int request, int pid, void *addr, int data) __asm__("___ptrace");
int lsk_ptrace(int request, int pid, void *addr, int data) {
    (void)pid; (void)addr; (void)data;
    if (request == 31 /* PT_DENY_ATTACH */) {
        set_errno(0); /* the 23G90 wrapper clears errno first */
        return 0;
    }
    set_errno(1 /* EPERM */);
    return -1;
}

int lsk_ptrace_2(int request, int pid, void *addr, int data) __asm__("_ptrace");
int lsk_ptrace_2(int request, int pid, void *addr, int data) {
    return lsk_ptrace(request, pid, addr, data);
}

int lsk_sigprocmask(int how, const void *set, void *oset) __asm__("_sigprocmask");
int lsk_sigprocmask(int how, const void *set, void *oset) {
    /* Same translation as __pthread_sigmask (thread.c); it returns an errno. */
    extern int lsk_pthread_sigmask(int how, const void *set, void *oset) __asm__("___pthread_sigmask");
    int rc = lsk_pthread_sigmask(how, set, oset);
    if (rc) { set_errno(rc); return -1; }
    return 0;
}

/* Darwin LP64 struct sigaction (16 bytes) vs kernel struct __sigaction (24 bytes). */
union darwin_sigaction_u {
    void (*__sa_handler)(int);
    void (*__sa_sigaction)(int, void *, void *);
};

struct darwin_sigaction {
    union darwin_sigaction_u __sigaction_u; /* offset  0, size 8 */
    uint32_t sa_mask;                       /* offset  8, size 4 */
    int32_t  sa_flags;                      /* offset 12, size 4 */
};
_Static_assert(sizeof(struct darwin_sigaction) == 16u, "Darwin LP64 struct sigaction");

struct darwin_kern_sigaction {
    union darwin_sigaction_u __sigaction_u;             /* offset  0, size 8 */
    void (*sa_tramp)(void *, int, int, void *, void *); /* offset  8, size 8 */
    uint32_t sa_mask;                                   /* offset 16, size 4 */
    int32_t  sa_flags;                                  /* offset 20, size 4 */
};
_Static_assert(sizeof(struct darwin_kern_sigaction) == 24u, "Darwin LP64 struct __sigaction");

struct bsd_linux_k_sigaction {
    void *handler;
    unsigned long flags;
    void *restorer;
    uint64_t mask;
};

/* Darwin signal number -> Linux (arm64). Matches thread.c k_d2l_sig. */
static const uint8_t bsd_d2l_sig[32] = {
    0, 1, 2, 3, 4, 5, 6, 0 /*EMT*/, 8, 9, 7 /*BUS*/, 11, 31 /*SYS*/, 13, 14, 15,
    23 /*URG*/, 19 /*STOP*/, 20 /*TSTP*/, 18 /*CONT*/, 17 /*CHLD*/, 21, 22, 29 /*IO*/,
    24, 25, 26, 27, 28 /*WINCH*/, 0 /*INFO*/, 10 /*USR1*/, 12 /*USR2*/
};

static struct darwin_sigaction g_sigact_shadow[32];
static volatile int g_sigact_lock;

static int bsd_is_protected_darwin_sig(int sig) {
    /* Never override Linux handlers for SIGQUIT(3), SIGILL(4), SIGTRAP(5),
     * SIGBUS(10->7), SIGSEGV(11), SIGSYS(12->31), SIGUSR2(31->12). */
    return sig == 3 || sig == 4 || sig == 5 || sig == 10 ||
           sig == 11 || sig == 12 || sig == 31;
}

static int bsd_sigaction_common(int sig, const void *act, void *oact, int is_kern) {
    if (sig <= 0 || sig >= 32) {
        set_errno(22 /* EINVAL */);
        return -1;
    }

    struct darwin_sigaction in_act;
    if (act) {
        if (is_kern) {
            struct darwin_kern_sigaction kact;
            long r = lsk_copy_bytes(&kact, act, sizeof(kact));
            if (r < 0) {
                set_errno(linux_to_darwin_errno(r));
                return -1;
            }
            in_act.__sigaction_u = kact.__sigaction_u;
            in_act.sa_mask = kact.sa_mask;
            in_act.sa_flags = kact.sa_flags;
        } else {
            long r = lsk_copy_bytes(&in_act, act, sizeof(in_act));
            if (r < 0) {
                set_errno(linux_to_darwin_errno(r));
                return -1;
            }
        }
        /* SIGKILL (9) and Darwin SIGSTOP (17) cannot be caught or ignored. */
        if (sig == 9 || sig == 17) {
            set_errno(22 /* EINVAL */);
            return -1;
        }
    }

    lsk_kenter();
    while (__atomic_exchange_n(&g_sigact_lock, 1, __ATOMIC_ACQUIRE)) {}

    struct darwin_sigaction prev = g_sigact_shadow[sig];
    if (oact) {
        long r = lsk_copy_bytes(oact, &prev, sizeof(prev));
        if (r < 0) {
            __atomic_store_n(&g_sigact_lock, 0, __ATOMIC_RELEASE);
            lsk_kexit();
            set_errno(linux_to_darwin_errno(r));
            return -1;
        }
    }

    if (act && LSK_GUEST_SIGNALS_ON) {
        /* Guest signal delivery: install or remove the Linux entry for the
         * signals lsk does not own; the owned ones dispatch from lsk's own
         * handlers (guest_signal.c). */
        g_sigact_shadow[sig] = in_act;
        lsk_guest_signal_sync_disposition(sig, (uintptr_t)in_act.__sigaction_u.__sa_handler,
                                          in_act.sa_mask, in_act.sa_flags);
    } else if (act) {
        if (sig == 13 /* SIGPIPE */) {
            uintptr_t h = (uintptr_t)in_act.__sigaction_u.__sa_handler;
            /* Forward SIG_DFL (0) / SIG_IGN (1) directly; for custom guest handlers
             * install Linux SIG_IGN so broken-pipe writes return EPIPE instead of
             * killing the process without a Darwin sigtramp. */
            struct bsd_linux_k_sigaction lsa = {
                .handler  = (h <= 1u) ? (void *)h : (void *)1,
                .flags    = 0,
                .restorer = 0,
                .mask     = 0,
            };
            long r = sys4(SYS_rt_sigaction, 13, (long)&lsa, 0, 8);
            if (r < 0) {
                __atomic_store_n(&g_sigact_lock, 0, __ATOMIC_RELEASE);
                lsk_kexit();
                set_errno(linux_to_darwin_errno(r));
                return -1;
            }
        } else if (bsd_is_protected_darwin_sig(sig)) {
            /* Protected LSK/loader signal: shadow only, never touch Linux disposition. */
        }
        g_sigact_shadow[sig] = in_act;
    }

    __atomic_store_n(&g_sigact_lock, 0, __ATOMIC_RELEASE);
    lsk_kexit();
    return 0;
}

/* Lock-free shadow read for signal handlers (guest_signal.c): the writer
 * may be the interrupted thread. Each field is read atomically; a racing
 * sigaction can pair a new handler with the old mask, as on any kernel
 * that does not serialize delivery against sigaction. */
int lsk_sig_guest_action(int sig, uintptr_t *handler, uint32_t *mask, int32_t *flags) {
    if (sig <= 0 || sig >= 32) return 0;
    *handler = __atomic_load_n((const uintptr_t *)(const void *)&g_sigact_shadow[sig].__sigaction_u, __ATOMIC_ACQUIRE);
    *mask = __atomic_load_n(&g_sigact_shadow[sig].sa_mask, __ATOMIC_RELAXED);
    *flags = __atomic_load_n(&g_sigact_shadow[sig].sa_flags, __ATOMIC_RELAXED);
    return 1;
}

/* SA_RESETHAND on delivery. */
void lsk_sig_guest_reset(int sig) {
    if (sig <= 0 || sig >= 32) return;
    __atomic_store_n((uintptr_t *)(void *)&g_sigact_shadow[sig].__sigaction_u, (uintptr_t)0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_sigact_shadow[sig].sa_flags, 0, __ATOMIC_RELAXED);
}

/* 0 = SIG_DFL, 1 = SIG_IGN, 2 = a guest handler (run only with
 * IOSWINE_GUEST_SIGNALS=1, else only shadowed). */
__attribute__((visibility("hidden"))) int lsk_sig_guest_disposition(int sig) {
    if (sig <= 0 || sig >= 32) return 0;
    uintptr_t h = __atomic_load_n((const uintptr_t *)(const void *)&g_sigact_shadow[sig].__sigaction_u, __ATOMIC_RELAXED);
    return h <= 1 ? (int)h : 2;
}

int lsk_sigaction(int sig, const void *act, void *oact) __asm__("_sigaction");
int lsk_sigaction(int sig, const void *act, void *oact) {
    return bsd_sigaction_common(sig, act, oact, 0);
}

int lsk_sigaction_c(int sig, const void *act, void *oact) __asm__("___sigaction");
int lsk_sigaction_c(int sig, const void *act, void *oact) {
    return bsd_sigaction_common(sig, act, oact, 1);
}

int lsk_sigpending(uint32_t *set) __asm__("_sigpending");
int lsk_sigpending(uint32_t *set) {
    if (!set) {
        set_errno(14 /* EFAULT */);
        return -1;
    }
    uint64_t lset = 0;
    long ret = sys2(SYS_rt_sigpending, (long)&lset, 8);
    if (ret < 0) {
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    uint32_t dset = 0;
    for (int i = 1; i < 32; i++) {
        if (bsd_d2l_sig[i] && (lset & (1ULL << (bsd_d2l_sig[i] - 1))))
            dset |= 1u << (i - 1);
    }
    ret = lsk_copy_bytes(set, &dset, sizeof(dset));
    if (ret < 0) {
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    return 0;
}

int lsk_sigaltstack(const void *ss, void *oss) __asm__("_sigaltstack");
int lsk_sigaltstack(const void *ss, void *oss) {
    if (!LSK_GUEST_SIGNALS_ON) {
        (void)ss; (void)oss;
        return 0;
    }
    uint8_t in[24], out[24];
    if (ss && lsk_copy_bytes(in, ss, sizeof(in)) < 0) {
        set_errno(14 /* EFAULT */);
        return -1;
    }
    long r = lsk_guest_sigaltstack(ss ? in : 0, oss ? out : 0);
    if (r == 0 && oss && lsk_copy_bytes(oss, out, sizeof(out)) < 0) r = -14;
    if (r < 0) {
        set_errno(linux_to_darwin_errno(r));
        return -1;
    }
    return 0;
}

int lsk_sigaltstack_m(const void *ss, void *oss) __asm__("___sigaltstack");
int lsk_sigaltstack_m(const void *ss, void *oss) {
    return lsk_sigaltstack(ss, oss);
}

/* ---------- MAC / Sandbox ---------- */

/* libsystem_sandbox (23G90) supplies its own 0x3ff0-byte token buffer
 * for operation 5. Its "invalid" sentinel is a *no extension needed*
 * result: the library consumes it locally without changing any rights.
 * WebKit's two helpers inherit TMPDIR; MobileGestalt is a local service. */
struct sandbox_issue_args {
    const char *extension_class;
    uint64_t type;
    const char *resource;
    uint64_t flags;
    char *token;
    int64_t target_pid;
    uint64_t pid_version;
};

/* Is path root itself or inside it? Both are absolute; ".." components
 * are refused so a granted prefix cannot name a sibling. */
static int sandbox_path_under(const char *path, const char *root, size_t n) {
    while (n && root[n - 1] == '/') --n;
    if (!n || root[0] != '/' || path[0] != '/' || mystrlen(path) < n || __builtin_memcmp(path, root, n) ||
        (path[n] && path[n] != '/'))
        return 0;
    for (const char *p = path; *p; ++p)
        if (p[0] == '/' && p[1] == '.' && p[2] == '.' && (!p[3] || p[3] == '/')) return 0;
    return 1;
}

/* The token below grants nothing: the WebKit helpers run as the UI
 * process's UID with no Seatbelt, so Unix permissions alone decide access.
 * WebKit still requires a successful issue before it loads or maps
 * anything it shares: file URLs and the main bundle (read), and the
 * app's own data container (WebKit website data, ContentRuleLists). */
static int sandbox_file_allowed(const char *path, int read_only, const char *exe) {
    const char *tmp = lsk_getenv("TMPDIR"), *home = lsk_getenv("HOME");
    if (tmp && sandbox_path_under(path, tmp, mystrlen(tmp))) return 1;
    if (home && sandbox_path_under(path, home, mystrlen(home))) return 1;
    if (!read_only || !exe) return 0;
    /* <dir>/<Name>.app/<Name>: the bundle directory, read-only. */
    size_t n = mystrlen(exe);
    while (n && exe[n - 1] != '/') --n;
    if (n < 6 || __builtin_memcmp(exe + n - 5, ".app/", 5)) return 0;
    return sandbox_path_under(path, exe, n - 1);
}

static long sandbox_issue_extension(void *arg) {
    struct sandbox_issue_args issue;
    char cls[64], resource[LSK_PATH_MAX];
    long rc = lsk_copy_bytes(&issue, arg, sizeof(issue));
    if (rc < 0) return rc;
    if (issue.type > 1) return -95; /* EOPNOTSUPP */
    rc = lsk_copy_path(cls, issue.extension_class, sizeof(cls));
    if (rc < 0) return rc;
    rc = lsk_copy_path(resource, issue.resource, sizeof(resource));
    if (rc < 0) return rc;
    if (issue.type == 0) {
        int read_only = !mystrcmp(cls, "com.apple.app-sandbox.read");
        if (!read_only && mystrcmp(cls, "com.apple.app-sandbox.read-write")) return -95;
        char exe[LSK_PATH_MAX];
        int have_exe = read_only && lsk_proc_pidpath((int)sys0(SYS_getpid), exe, sizeof(exe)) > 0;
        if (!sandbox_file_allowed(resource, read_only, have_exe ? exe : NULL)) return -95;
    } else if (mystrcmp(cls, "com.apple.webkit.extension.mach") || mystrcmp(resource, "com.apple.mobilegestalt.xpc")) {
        return -95;
    }
    return lsk_copy_bytes(issue.token, "invalid", sizeof("invalid"));
}

int lsk_mac_syscall(const char *policy, int call, void *arg) __asm__("___mac_syscall");
int lsk_mac_syscall(const char *policy, int call, void *arg) {
    if (call != 5 && call != 6) return 0;
    char name[sizeof("Sandbox")];
    long rc = lsk_copy_path(name, policy, sizeof(name));
    if (rc == -36 || (!rc && mystrcmp(name, "Sandbox"))) return 0; /* other MAC policy */
    /* No issuer/consumer for an actual transferable Seatbelt grant. Never
     * return a successful issue with uninitialized bytes or a bogus handle. */
    if (!rc) rc = call == 5 ? sandbox_issue_extension(arg) : -95;
    if (!rc) return 0;
    set_errno(rc == -95 ? 45 /* ENOTSUP */ : linux_to_darwin_errno(rc));
    return -1;
}

int lsk_sandbox_ms(const char *policy, int call, void *arg) __asm__("___sandbox_ms");
int lsk_sandbox_ms(const char *policy, int call, void *arg) {
    return lsk_mac_syscall(policy, call, arg);
}

int lsk_mac_execve(const char *fname, char **argv, char **envv, void *mac_p) __asm__("___mac_execve");
int lsk_mac_execve(const char *fname, char **argv, char **envv, void *mac_p) {
    (void)fname; (void)argv; (void)envv; (void)mac_p;
    iosw_gap("stub", "___mac_execve", NULL, IOSW_GAP_CALLER());
    set_errno(45); /* ENOTSUP */
    return -1;
}

int lsk_sandbox_me(const char *fname, char **argv, char **envv, void *mac_p) __asm__("___sandbox_me");
int lsk_sandbox_me(const char *fname, char **argv, char **envv, void *mac_p) {
    return lsk_mac_execve(fname, argv, envv, mac_p);
}

int lsk_mac_get_fd(int fd, void *mac_p) __asm__("___mac_get_fd");
int lsk_mac_get_fd(int fd, void *mac_p) {
    (void)fd; (void)mac_p;
    return 0;
}

int lsk_mac_get_file(const char *path_p, void *mac_p) __asm__("___mac_get_file");
int lsk_mac_get_file(const char *path_p, void *mac_p) {
    (void)path_p; (void)mac_p;
    return 0;
}

int lsk_mac_get_link(const char *path_p, void *mac_p) __asm__("___mac_get_link");
int lsk_mac_get_link(const char *path_p, void *mac_p) {
    (void)path_p; (void)mac_p;
    return 0;
}

int lsk_mac_get_mount(const char *path_p, void *mac_p) __asm__("___mac_get_mount");
int lsk_mac_get_mount(const char *path_p, void *mac_p) {
    (void)path_p; (void)mac_p;
    return 0;
}

int lsk_mac_get_pid(int pid, void *mac_p) __asm__("___mac_get_pid");
int lsk_mac_get_pid(int pid, void *mac_p) {
    (void)pid; (void)mac_p;
    return 0;
}

int lsk_mac_get_proc(void *mac_p) __asm__("___mac_get_proc");
int lsk_mac_get_proc(void *mac_p) {
    (void)mac_p;
    return 0;
}

int lsk_mac_getfsstat(void *buf, size_t bufsize, void *mac_p, int flags) __asm__("___mac_getfsstat");
int lsk_mac_getfsstat(void *buf, size_t bufsize, void *mac_p, int flags) {
    (void)buf; (void)bufsize; (void)mac_p; (void)flags;
    return 0;
}

int lsk_mac_mount(const char *type, const char *path, int flags, void *data, void *mac_p) __asm__("___mac_mount");
int lsk_mac_mount(const char *type, const char *path, int flags, void *data, void *mac_p) {
    (void)type; (void)path; (void)flags; (void)data; (void)mac_p;
    set_errno(45);
    return -1;
}

int lsk_sandbox_mm(const char *type, const char *path, int flags, void *data, void *mac_p) __asm__("___sandbox_mm");
int lsk_sandbox_mm(const char *type, const char *path, int flags, void *data, void *mac_p) {
    return lsk_mac_mount(type, path, flags, data, mac_p);
}

int lsk_mac_set_fd(int fd, void *mac_p) __asm__("___mac_set_fd");
int lsk_mac_set_fd(int fd, void *mac_p) {
    (void)fd; (void)mac_p;
    return 0;
}

int lsk_mac_set_file(const char *path_p, void *mac_p) __asm__("___mac_set_file");
int lsk_mac_set_file(const char *path_p, void *mac_p) {
    (void)path_p; (void)mac_p;
    return 0;
}

int lsk_mac_set_link(const char *path_p, void *mac_p) __asm__("___mac_set_link");
int lsk_mac_set_link(const char *path_p, void *mac_p) {
    (void)path_p; (void)mac_p;
    return 0;
}

int lsk_mac_set_proc(void *mac_p) __asm__("___mac_set_proc");
int lsk_mac_set_proc(void *mac_p) {
    (void)mac_p;
    return 0;
}

int lsk_sandbox_msp(void *mac_p) __asm__("___sandbox_msp");
int lsk_sandbox_msp(void *mac_p) {
    return lsk_mac_set_proc(mac_p);
}

/* ---------- Memorystatus ---------- */

/* memorystatus_control and __memorystatus_available_memory: lsk_mem.c. */

int lsk_memorystatus_get_level(uint32_t *level) __asm__("_memorystatus_get_level");
int lsk_memorystatus_get_level(uint32_t *level) {
    if (level) *level = 0;
    return 0;
}

/* ---------- Coalition ---------- */

int lsk_coalition_create(uint64_t *cid_out, uint32_t flags) __asm__("_coalition_create");
int lsk_coalition_create(uint64_t *cid_out, uint32_t flags) {
    (void)flags;
    if (cid_out) *cid_out = 1;
    return 0;
}

int lsk_coalition_terminate(uint64_t cid, uint32_t flags) __asm__("_coalition_terminate");
int lsk_coalition_terminate(uint64_t cid, uint32_t flags) {
    (void)cid; (void)flags;
    return 0;
}

int lsk_coalition_reap(uint64_t cid, uint32_t flags) __asm__("_coalition_reap");
int lsk_coalition_reap(uint64_t cid, uint32_t flags) {
    (void)cid; (void)flags;
    return 0;
}

int lsk_coalition(uint32_t operation, uint64_t *cid, uint32_t flags) __asm__("___coalition");
int lsk_coalition(uint32_t operation, uint64_t *cid, uint32_t flags) {
    (void)operation; (void)flags;
    if (cid && *cid == 0) *cid = 1;
    return 0;
}

int lsk_coalition_info(uint32_t flavor, uint64_t *cid, void *buffer, size_t *bufsize) __asm__("___coalition_info");
int lsk_coalition_info(uint32_t flavor, uint64_t *cid, void *buffer, size_t *bufsize) {
    (void)flavor; (void)cid; (void)buffer; (void)bufsize;
    return 0;
}

int lsk_coalition_ledger(uint32_t operation, uint64_t cid, void *param) __asm__("___coalition_ledger");
int lsk_coalition_ledger(uint32_t operation, uint64_t cid, void *param) {
    (void)operation; (void)cid; (void)param;
    return 0;
}

int lsk_proc_listcoalitions(int flavor, int type, void *buffer, size_t buffersize) __asm__("_proc_listcoalitions");
int lsk_proc_listcoalitions(int flavor, int type, void *buffer, size_t buffersize) {
    (void)flavor; (void)type; (void)buffer; (void)buffersize;
    return 0;
}

int lsk_posix_spawnattr_setcoalition_np(void *attr, uint64_t cid, int type, int role) __asm__("_posix_spawnattr_setcoalition_np");
int lsk_posix_spawnattr_setcoalition_np(void *attr, uint64_t cid, int type, int role) {
    (void)attr; (void)cid; (void)type; (void)role;
    return 0;
}

int lsk_kpersona_pidinfo(int pid, void *info) __asm__("_kpersona_pidinfo");
int lsk_kpersona_pidinfo(int pid, void *info) {
    (void)pid;
    (void)info;
    set_errno(3); /* ESRCH */
    return -1;
}

int lsk_kpersona_info(uint64_t id, void *info) __asm__("_kpersona_info");
int lsk_kpersona_info(uint64_t id, void *info) {
    (void)id;
    (void)info;
    set_errno(3); /* ESRCH */
    return -1;
}

int lsk_kpersona_get(void *id) __asm__("_kpersona_get");
int lsk_kpersona_get(void *id) {
    (void)id;
    set_errno(3); /* ESRCH */
    return -1;
}

int lsk_kpersona_find(void *info, size_t *idcnt, void *idlist) __asm__("_kpersona_find");
int lsk_kpersona_find(void *info, size_t *idcnt, void *idlist) {
    (void)info; (void)idcnt; (void)idlist;
    set_errno(3); /* ESRCH */
    return -1;
}

int lsk_kpersona_find_by_type(int type, size_t *idcnt, void *idlist) __asm__("_kpersona_find_by_type");
int lsk_kpersona_find_by_type(int type, size_t *idcnt, void *idlist) {
    (void)type; (void)idcnt; (void)idlist;
    set_errno(3); /* ESRCH */
    return -1;
}

int lsk_kpersona_alloc(void *info, void *id) __asm__("_kpersona_alloc");
int lsk_kpersona_alloc(void *info, void *id) {
    (void)info; (void)id;
    set_errno(1); /* EPERM */
    return -1;
}

int lsk_kpersona_palloc(void *info, void *id) __asm__("_kpersona_palloc");
int lsk_kpersona_palloc(void *info, void *id) {
    (void)info; (void)id;
    set_errno(1); /* EPERM */
    return -1;
}

int lsk_kpersona_dealloc(uint64_t id) __asm__("_kpersona_dealloc");
int lsk_kpersona_dealloc(uint64_t id) {
    (void)id;
    set_errno(3); /* ESRCH */
    return -1;
}

int lsk_kpersona_getpath(uint64_t id, char *path, size_t *pathlen) __asm__("_kpersona_getpath");
int lsk_kpersona_getpath(uint64_t id, char *path, size_t *pathlen) {
    (void)id; (void)path; (void)pathlen;
    set_errno(3); /* ESRCH */
    return -1;
}

struct darwin_rlimit {
    uint64_t rlim_cur;
    uint64_t rlim_max;
};

static int darwin_to_linux_rlimit(int which) {
    which &= 0xff;
    switch (which) {
        case 0: return 0; /* RLIMIT_CPU */
        case 1: return 1; /* RLIMIT_FSIZE */
        case 2: return 2; /* RLIMIT_DATA */
        case 3: return 3; /* RLIMIT_STACK */
        case 4: return 4; /* RLIMIT_CORE */
        case 5: return 9; /* RLIMIT_AS */
        case 6: return 8; /* RLIMIT_MEMLOCK */
        case 7: return 6; /* RLIMIT_NPROC */
        case 8: return 7; /* RLIMIT_NOFILE */
        default: return which;
    }
}

int lsk_getrlimit(int which, struct darwin_rlimit *rlp) __asm__("_getrlimit");
int lsk_getrlimit(int which, struct darwin_rlimit *rlp) {
    if (!rlp) {
        set_errno(14); /* EFAULT */
        return -1;
    }
    int lres = darwin_to_linux_rlimit(which);
    long ret = sys4(SYS_prlimit64, 0, lres, 0, (long)rlp);
    if (ret < 0) {
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    if (rlp->rlim_cur == ~0ULL) rlp->rlim_cur = 0x7fffffffffffffffULL;
    if (rlp->rlim_max == ~0ULL) rlp->rlim_max = 0x7fffffffffffffffULL;
    return 0;
}

int lsk_getrlimit_m(int which, struct darwin_rlimit *rlp) __asm__("___getrlimit");
int lsk_getrlimit_m(int which, struct darwin_rlimit *rlp) {
    return lsk_getrlimit(which, rlp);
}

int lsk_setrlimit(int which, const struct darwin_rlimit *rlp) __asm__("_setrlimit");
int lsk_setrlimit(int which, const struct darwin_rlimit *rlp) {
    if (!rlp) {
        set_errno(14); /* EFAULT */
        return -1;
    }
    struct darwin_rlimit lrl = *rlp;
    if (lrl.rlim_cur == 0x7fffffffffffffffULL) lrl.rlim_cur = ~0ULL;
    if (lrl.rlim_max == 0x7fffffffffffffffULL) lrl.rlim_max = ~0ULL;
    int lres = darwin_to_linux_rlimit(which);
    long ret = sys4(SYS_prlimit64, 0, lres, (long)&lrl, 0);
    if (ret < 0) {
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    return 0;
}

int lsk_setrlimit_m(int which, const struct darwin_rlimit *rlp) __asm__("___setrlimit");
int lsk_setrlimit_m(int which, const struct darwin_rlimit *rlp) {
    return lsk_setrlimit(which, rlp);
}

int lsk_proc_rlimit_control(int pid, int flavor, void *arg) __asm__("_proc_rlimit_control");
int lsk_proc_rlimit_control(int pid, int flavor, void *arg) {
    (void)pid; (void)flavor; (void)arg;
    return 0;
}

int lsk_proc_name(int pid, void *buffer, uint32_t buffersize) __asm__("_proc_name");
int lsk_proc_name(int pid, void *buffer, uint32_t buffersize) {
    (void)pid;
    const char name[] = "ioswine";
    uint32_t len = 7;
    if (!buffer || buffersize == 0) return 0;
    if (buffersize <= len) len = buffersize - 1;
    for (uint32_t i = 0; i < len; i++) {
        ((char *)buffer)[i] = name[i];
    }
    ((char *)buffer)[len] = '\0';
    return len;
}


/* statfs / fstatfs: Linux struct statfs (arm64) -> Darwin struct statfs (64-bit inode variant, 2168 bytes). */
static void lsk_fill_darwin_statfs(const uint64_t *ls, uint8_t *d, const char *path) {
    /* Linux arm64 statfs: f_type, f_bsize, f_blocks, f_bfree, f_bavail, f_files, f_ffree, f_fsid(2x i32), f_namelen,
     * f_frsize, f_flags, spare[4]  (all 64-bit words except fsid) */
    for (int i = 0; i < 2168; i++) d[i] = 0;
    *(uint32_t *)(d + 0) = (uint32_t)ls[1];          /* f_bsize */
    *(int32_t *)(d + 4) = (int32_t)ls[1];            /* f_iosize */
    *(uint64_t *)(d + 8) = ls[2];                    /* f_blocks */
    *(uint64_t *)(d + 16) = ls[3];                   /* f_bfree */
    *(uint64_t *)(d + 24) = ls[4];                   /* f_bavail */
    *(uint64_t *)(d + 32) = ls[5];                   /* f_files */
    *(uint64_t *)(d + 40) = ls[6];                   /* f_ffree */
    *(uint64_t *)(d + 48) = ls[7];                   /* f_fsid */
    *(uint32_t *)(d + 56) = 501;                     /* f_owner */
    *(uint32_t *)(d + 60) = 0x1c;                    /* f_type: apfs-like */
    *(uint32_t *)(d + 64) = 0x00001080;              /* f_flags: MNT_LOCAL | MNT_CPROTECT */
    *(uint32_t *)(d + 68) = 0;                       /* f_fssubtype */
    const char *fst = "apfs";
    for (int i = 0; fst[i]; i++) d[72 + i] = (uint8_t)fst[i];   /* f_fstypename[16] */
    const char *mnt = "/";
    (void)path;
    d[88] = (uint8_t)mnt[0];                                       /* f_mntonname[1024] */
    const char *from = "/dev/disk1s1";
    for (int i = 0; from[i]; i++) d[1112 + i] = (uint8_t)from[i];   /* f_mntfromname[1024] */
}

int lsk_statfs(const char *path, void *buf) __asm__("_statfs");
int lsk_statfs(const char *path, void *buf) {
    char rbuf[LSK_PATH_MAX];
    path = lsk_path_remap(path, rbuf, sizeof(rbuf));
    uint64_t ls[15];
    long r = sys2(SYS_statfs, (long)path, (long)ls);
    if (r < 0) { set_errno(linux_to_darwin_errno(r)); return -1; }
    lsk_fill_darwin_statfs(ls, (uint8_t *)buf, path);
    return 0;
}
int lsk_statfs64(const char *path, void *buf) __asm__("_statfs64");
int lsk_statfs64(const char *path, void *buf) { return lsk_statfs(path, buf); }

int lsk_fstatfs(int fd, void *buf) __asm__("_fstatfs");
int lsk_fstatfs(int fd, void *buf) {
    uint64_t ls[15];
    long r = sys2(SYS_fstatfs, fd, (long)ls);
    if (r < 0) { set_errno(linux_to_darwin_errno(r)); return -1; }
    lsk_fill_darwin_statfs(ls, (uint8_t *)buf, 0);
    return 0;
}
int lsk_fstatfs64(int fd, void *buf) __asm__("_fstatfs64");
int lsk_fstatfs64(int fd, void *buf) { return lsk_fstatfs(fd, buf); }

/* getfsstat: report a single mounted filesystem, the app container (or /). */
#define LSK_DARWIN_STATFS_SIZE 2168
const char *container_home(void);
int lsk_getfsstat(void *buf, int bufsize, int flags) __asm__("_getfsstat");
int lsk_getfsstat(void *buf, int bufsize, int flags) {
    (void)flags;
    if (bufsize < 0) { set_errno(22); return -1; }
    if (!buf) return 1;
    if (bufsize < LSK_DARWIN_STATFS_SIZE) return 0;
    const char *home = container_home();
    if (lsk_statfs(home && home[0] ? home : "/", buf) < 0 && lsk_statfs("/", buf) < 0) return -1;
    return 1;
}
int lsk_getfsstat64(void *buf, int bufsize, int flags) __asm__("_getfsstat64");
int lsk_getfsstat64(void *buf, int bufsize, int flags) { return lsk_getfsstat(buf, bufsize, flags); }

/* Path xattrs. Darwin names have no namespace; Linux keeps them under "user.". */
#define LSK_XATTR_NOFOLLOW 0x0001
#define LSK_XATTR_CREATE   0x0002
#define LSK_XATTR_REPLACE  0x0004
#define LSK_XATTR_LIST_MAX 16384
static const char lsk_xattr_ns[] = "user.";

static int lsk_xattr_err(long r) {
    if (r == -61 /* ENODATA */) return 93;           /* Darwin ENOATTR */
    if (r == -95 /* EOPNOTSUPP */) return 45;        /* Darwin ENOTSUP */
    return linux_to_darwin_errno(r);
}

static int lsk_xattr_name(const char *name, char *nbuf, size_t nlen) {
    if (!name) return 14; /* EFAULT */
    size_t n = 0;
    while (name[n]) n++;
    if (n == 0) return 22;
    if (n > 127 || n + sizeof(lsk_xattr_ns) > nlen) return 63; /* ENAMETOOLONG */
    for (size_t i = 0; i < sizeof(lsk_xattr_ns) - 1; i++) nbuf[i] = lsk_xattr_ns[i];
    for (size_t i = 0; i <= n; i++) nbuf[sizeof(lsk_xattr_ns) - 1 + i] = name[i];
    return 0;
}

static int lsk_xattr_prep(const char *path, const char *name, char *rbuf, size_t rlen,
                          const char **mapped, char *nbuf, size_t nlen) {
    if (!path) return 14; /* EFAULT */
    if (nbuf) {
        int e = lsk_xattr_name(name, nbuf, nlen);
        if (e) return e;
    }
    *mapped = lsk_path_remap(path, rbuf, rlen);
    return 0;
}

static long lsk_xattr_filter_list(const char *list, long r, char *namebuf, size_t size) {
    if (r == -95) return 0; /* no xattr support: an empty list, as on Darwin filesystems without EAs */
    if (r < 0) { set_errno(r == -34 ? 7 /* E2BIG */ : lsk_xattr_err(r)); return -1; }
    /* Keep only user.* entries, without the prefix. */
    size_t out = 0, k = sizeof(lsk_xattr_ns) - 1;
    for (long i = 0; i < r;) {
        long len = 0;
        while (i + len < r && list[i + len]) len++;
        int user = len > (long)k;
        for (size_t j = 0; user && j < k; j++) user = list[i + j] == lsk_xattr_ns[j];
        if (user) {
            size_t n = (size_t)(len - (long)k) + 1;
            if (namebuf && size) {
                if (out + n > size) { set_errno(34 /* ERANGE */); return -1; }
                for (size_t j = 0; j < n - 1; j++) namebuf[out + j] = list[i + (long)k + (long)j];
                namebuf[out + n - 1] = 0;
            }
            out += n;
        }
        i += len + 1;
    }
    return (long)out;
}

long lsk_getxattr(const char *path, const char *name, void *value, size_t size, uint32_t position, int options) __asm__("_getxattr");
long lsk_getxattr(const char *path, const char *name, void *value, size_t size, uint32_t position, int options) {
    char rbuf[LSK_PATH_MAX], nbuf[160];
    const char *p;
    int e = lsk_xattr_prep(path, name, rbuf, sizeof(rbuf), &p, nbuf, sizeof(nbuf));
    if (!e && position) e = 22; /* only the resource fork supports offsets */
    if (e) { set_errno(e); return -1; }
    long r = sys4((options & LSK_XATTR_NOFOLLOW) ? SYS_lgetxattr : SYS_getxattr,
                  (long)p, (long)nbuf, (long)(value ? value : 0), (long)(value ? size : 0));
    if (r < 0) { set_errno(lsk_xattr_err(r)); return -1; }
    return r;
}

int lsk_setxattr(const char *path, const char *name, const void *value, size_t size, uint32_t position, int options) __asm__("_setxattr");
int lsk_setxattr(const char *path, const char *name, const void *value, size_t size, uint32_t position, int options) {
    char rbuf[LSK_PATH_MAX], nbuf[160];
    const char *p;
    int e = lsk_xattr_prep(path, name, rbuf, sizeof(rbuf), &p, nbuf, sizeof(nbuf));
    if (!e && position) e = 22;
    if (!e && (options & LSK_XATTR_CREATE) && (options & LSK_XATTR_REPLACE)) e = 22;
    if (e) { set_errno(e); return -1; }
    int lflags = ((options & LSK_XATTR_CREATE) ? 1 : 0) | ((options & LSK_XATTR_REPLACE) ? 2 : 0);
    long r = sys5((options & LSK_XATTR_NOFOLLOW) ? SYS_lsetxattr : SYS_setxattr,
                  (long)p, (long)nbuf, (long)value, (long)size, lflags);
    if (r < 0) { set_errno(lsk_xattr_err(r)); return -1; }
    return 0;
}

int lsk_removexattr(const char *path, const char *name, int options) __asm__("_removexattr");
int lsk_removexattr(const char *path, const char *name, int options) {
    char rbuf[LSK_PATH_MAX], nbuf[160];
    const char *p;
    int e = lsk_xattr_prep(path, name, rbuf, sizeof(rbuf), &p, nbuf, sizeof(nbuf));
    if (e) { set_errno(e); return -1; }
    long r = sys2((options & LSK_XATTR_NOFOLLOW) ? SYS_lremovexattr : SYS_removexattr, (long)p, (long)nbuf);
    if (r < 0) { set_errno(lsk_xattr_err(r)); return -1; }
    return 0;
}

long lsk_listxattr(const char *path, char *namebuf, size_t size, int options) __asm__("_listxattr");
long lsk_listxattr(const char *path, char *namebuf, size_t size, int options) {
    char rbuf[LSK_PATH_MAX], list[LSK_XATTR_LIST_MAX];
    const char *p;
    int e = lsk_xattr_prep(path, 0, rbuf, sizeof(rbuf), &p, 0, 0);
    if (e) { set_errno(e); return -1; }
    long r = sys3((options & LSK_XATTR_NOFOLLOW) ? SYS_llistxattr : SYS_listxattr, (long)p, (long)list, sizeof(list));
    return lsk_xattr_filter_list(list, r, namebuf, size);
}

long lsk_fgetxattr(int fd, const char *name, void *value, size_t size, uint32_t position, int options) __asm__("_fgetxattr");
long lsk_fgetxattr(int fd, const char *name, void *value, size_t size, uint32_t position, int options) {
    (void)options;
    char nbuf[160];
    int e = lsk_xattr_name(name, nbuf, sizeof(nbuf));
    if (!e && position) e = 22;
    if (e) { set_errno(e); return -1; }
    long r = sys4(SYS_fgetxattr, fd, (long)nbuf, (long)(value ? value : 0), (long)(value ? size : 0));
    if (r < 0) { set_errno(lsk_xattr_err(r)); return -1; }
    return r;
}

int lsk_fsetxattr(int fd, const char *name, const void *value, size_t size, uint32_t position, int options) __asm__("_fsetxattr");
int lsk_fsetxattr(int fd, const char *name, const void *value, size_t size, uint32_t position, int options) {
    char nbuf[160];
    int e = lsk_xattr_name(name, nbuf, sizeof(nbuf));
    if (!e && position) e = 22;
    if (!e && (options & LSK_XATTR_CREATE) && (options & LSK_XATTR_REPLACE)) e = 22;
    if (e) { set_errno(e); return -1; }
    int lflags = ((options & LSK_XATTR_CREATE) ? 1 : 0) | ((options & LSK_XATTR_REPLACE) ? 2 : 0);
    long r = sys5(SYS_fsetxattr, fd, (long)nbuf, (long)value, (long)size, lflags);
    if (r < 0) { set_errno(lsk_xattr_err(r)); return -1; }
    return 0;
}

int lsk_fremovexattr(int fd, const char *name, int options) __asm__("_fremovexattr");
int lsk_fremovexattr(int fd, const char *name, int options) {
    (void)options;
    char nbuf[160];
    int e = lsk_xattr_name(name, nbuf, sizeof(nbuf));
    if (e) { set_errno(e); return -1; }
    long r = sys2(SYS_fremovexattr, fd, (long)nbuf);
    if (r < 0) { set_errno(lsk_xattr_err(r)); return -1; }
    return 0;
}

long lsk_flistxattr(int fd, char *namebuf, size_t size, int options) __asm__("_flistxattr");
long lsk_flistxattr(int fd, char *namebuf, size_t size, int options) {
    (void)options;
    char list[LSK_XATTR_LIST_MAX];
    long r = sys3(SYS_flistxattr, fd, (long)list, sizeof(list));
    return lsk_xattr_filter_list(list, r, namebuf, size);
}

int lsk_getrusage(int who, void *r_usage) __asm__("_getrusage");
int lsk_getrusage(int who, void *r_usage) {
    if (!r_usage) { set_errno(14 /* EFAULT */); return -1; }
    if (who != 0 /* RUSAGE_SELF */ && who != -1 /* RUSAGE_CHILDREN */) {
        set_errno(22 /* EINVAL */);
        return -1;
    }
    struct {
        int64_t ut_sec, ut_usec;
        int64_t st_sec, st_usec;
        long rest[14];
    } lru;
    long r = sys2(SYS_getrusage, who, (long)&lru);
    if (r < 0) {
        set_errno(linux_to_darwin_errno(r));
        return -1;
    }
    struct {
        int64_t ut_sec; int32_t ut_usec; int32_t ut_pad;
        int64_t st_sec; int32_t st_usec; int32_t st_pad;
        long rest[14];
    } dru;
    dru.ut_sec = lru.ut_sec;
    dru.ut_usec = (int32_t)lru.ut_usec;
    dru.ut_pad = 0;
    dru.st_sec = lru.st_sec;
    dru.st_usec = (int32_t)lru.st_usec;
    dru.st_pad = 0;
    for (int i = 0; i < 14; i++) dru.rest[i] = lru.rest[i];
    long cr = lsk_copy_bytes(r_usage, &dru, sizeof(dru));
    if (cr < 0) { set_errno(linux_to_darwin_errno(cr)); return -1; }
    return 0;
}

int lsk_statfs_ext(const char *path, void *buf, void *ext, unsigned int flags) __asm__("_statfs_ext");
int lsk_statfs_ext(const char *path, void *buf, void *ext, unsigned int flags) {
    (void)ext; (void)flags;
    return lsk_statfs(path, buf);
}

int lsk_fstatfs_ext(int fd, void *buf, void *ext, unsigned int flags) __asm__("_fstatfs_ext");
int lsk_fstatfs_ext(int fd, void *buf, void *ext, unsigned int flags) {
    (void)ext; (void)flags;
    return lsk_fstatfs(fd, buf);
}

/* I/O policy: report IOPOL_DEFAULT (0), accept any set. */
/* Per-iotype policy storage so Foundation NSFileCoordinator's
 * setiopolicy_np(IOPOL_TYPE_VFS_MATERIALIZE_DATALESS_FILES, ..., OFF) +
 * getiopolicy_np() round-trip assertion succeeds. */
static int g_iopolicy_proc[16];
static struct { long tid; int val[16]; } g_iopolicy_thr[64];

static int *iopolicy_slot(int iotype, int scope, int create) {
    if (iotype < 0 || iotype >= 16) return NULL;
    if (scope == 1 /* IOPOL_SCOPE_THREAD */) {
        long tid = sys0(SYS_gettid);
        int free_idx = -1;
        for (int i = 0; i < 64; i++) {
            long cur = __atomic_load_n(&g_iopolicy_thr[i].tid, __ATOMIC_ACQUIRE);
            if (cur == tid) return &g_iopolicy_thr[i].val[iotype];
            if (cur == 0 && free_idx < 0) free_idx = i;
        }
        if (create && free_idx >= 0) {
            long zero = 0;
            if (__atomic_compare_exchange_n(&g_iopolicy_thr[free_idx].tid, &zero, tid,
                                            0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                for (int k = 0; k < 16; k++)
                    __atomic_store_n(&g_iopolicy_thr[free_idx].val[k], 0, __ATOMIC_RELAXED);
                return &g_iopolicy_thr[free_idx].val[iotype];
            }
        }
        return NULL;
    }
    return &g_iopolicy_proc[iotype];
}

int lsk_getiopolicy_np(int iotype, int scope) __asm__("_getiopolicy_np");
int lsk_getiopolicy_np(int iotype, int scope) {
    int *slot = iopolicy_slot(iotype, scope, 0);
    if (slot) return __atomic_load_n(slot, __ATOMIC_ACQUIRE);
    return 0;
}
int lsk_setiopolicy_np(int iotype, int scope, int policy) __asm__("_setiopolicy_np");
int lsk_setiopolicy_np(int iotype, int scope, int policy) {
    int *slot = iopolicy_slot(iotype, scope, 1);
    if (slot) __atomic_store_n(slot, policy, __ATOMIC_RELEASE);
    return 0;
}

/* Guarded fd variants (xnu guarded fds): guards are not enforced here, forward to the plain calls. */
extern int lsk_close_for_guarded(int fd) __asm__("_close");
int lsk_guarded_close_np(int fd, const void *guard) __asm__("_guarded_close_np");
int lsk_guarded_close_np(int fd, const void *guard) { (void)guard; return lsk_close_for_guarded(fd); }
ssize_t lsk_guarded_write_np(int fd, const void *guard, const void *buf, size_t n) __asm__("_guarded_write_np");
ssize_t lsk_guarded_write_np(int fd, const void *guard, const void *buf, size_t n) { (void)guard; return lsk_write(fd, buf, n); }
ssize_t lsk_guarded_pwrite_np(int fd, const void *guard, const void *buf, size_t n, int64_t off) __asm__("_guarded_pwrite_np");
ssize_t lsk_guarded_pwrite_np(int fd, const void *guard, const void *buf, size_t n, int64_t off) { (void)guard; return lsk_pwrite(fd, buf, n, off); }
ssize_t lsk_guarded_writev_np(int fd, const void *guard, const void *iov, int cnt) __asm__("_guarded_writev_np");
ssize_t lsk_guarded_writev_np(int fd, const void *guard, const void *iov, int cnt) { (void)guard; return lsk_writev(fd, iov, cnt); }
int lsk_change_fdguard_np(int fd, const void *g, unsigned gf, const void *ng, unsigned ngf, int *fdflagsp) __asm__("_change_fdguard_np");
int lsk_change_fdguard_np(int fd, const void *g, unsigned gf, const void *ng, unsigned ngf, int *fdflagsp) { (void)fd; (void)g; (void)gf; (void)ng; (void)ngf; (void)fdflagsp; return 0; }

/* ---------- Wave 13A: Top-25 BSD filesystem, process & credential calls ---------- */

int lsk_fclonefileat(int srcfd, int dst_dirfd, const char *dst, uint32_t flags) __asm__("_fclonefileat");
int lsk_fclonefileat(int srcfd, int dst_dirfd, const char *dst, uint32_t flags) {
    if (flags & ~0x0fu) {
        set_errno(22 /* EINVAL */);
        return -1;
    }
    char guest[LSK_PATH_MAX], mapped[LSK_PATH_MAX];
    long ret = lsk_copy_path(guest, dst, sizeof(guest));
    if (ret < 0) {
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    const char *rdst = lsk_path_remap(guest, mapped, sizeof(mapped));

    struct linux_stat64 st;
    ret = sys2(SYS_fstat, srcfd, (long)&st);
    if (ret < 0) {
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    if ((st.st_mode & 0170000u) != 0100000u) {
        set_errno(45 /* ENOTSUP */);
        return -1;
    }

    int dfd = (guest[0] == '/') ? AT_FDCWD : translate_at_fd(dst_dirfd);
    long dstfd = sys4(SYS_openat, dfd, (long)rdst,
                      01 /* O_WRONLY */ | 0100 /* O_CREAT */ | 0200 /* O_EXCL */ | 02000000 /* O_CLOEXEC */,
                      st.st_mode & 0777u);
    if (dstfd < 0) {
        set_errno(linux_to_darwin_errno(dstfd));
        return -1;
    }

    /* Try Linux FICLONE ioctl first; fall back to pread64+write preserving srcfd offset. */
    long cr = sys3(SYS_ioctl, dstfd, 0x40049409UL /* FICLONE */, srcfd);
    if (cr < 0) {
        uint8_t buf[8192];
        int64_t off = 0;
        for (;;) {
            long nr = sys4(SYS_pread64, srcfd, (long)buf, sizeof(buf), off);
            if (nr < 0) {
                sys1(SYS_close, dstfd);
                sys3(SYS_unlinkat, dfd, (long)rdst, 0);
                set_errno(linux_to_darwin_errno(nr));
                return -1;
            }
            if (nr == 0) break;
            size_t woff = 0;
            while (woff < (size_t)nr) {
                long nw = sys3(SYS_write, dstfd, (long)(buf + woff), (size_t)nr - woff);
                if (nw < 0) {
                    sys1(SYS_close, dstfd);
                    sys3(SYS_unlinkat, dfd, (long)rdst, 0);
                    set_errno(linux_to_darwin_errno(nw));
                    return -1;
                }
                woff += (size_t)nw;
            }
            off += nr;
        }
    }

    sys1(SYS_close, dstfd);
    return 0;
}

int lsk_clonefileat(int src_dirfd, const char *src, int dst_dirfd, const char *dst, uint32_t flags) __asm__("_clonefileat");
int lsk_clonefileat(int src_dirfd, const char *src, int dst_dirfd, const char *dst, uint32_t flags) {
    if (flags & ~0x0fu) {
        set_errno(22 /* EINVAL */);
        return -1;
    }
    char sguest[LSK_PATH_MAX], smapped[LSK_PATH_MAX];
    long ret = lsk_copy_path(sguest, src, sizeof(sguest));
    if (ret < 0) {
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    const char *rsrc = lsk_path_remap(sguest, smapped, sizeof(smapped));
    int sfd = (sguest[0] == '/') ? AT_FDCWD : translate_at_fd(src_dirfd);
    int oflags = 0 /* O_RDONLY */ | 02000000 /* O_CLOEXEC */;
    if (flags & 1u /* CLONE_NOFOLLOW */) oflags |= 0100000 /* O_NOFOLLOW (arm64) */;
    long srcfd = sys4(SYS_openat, sfd, (long)rsrc, oflags, 0);
    if (srcfd < 0) {
        set_errno(linux_to_darwin_errno(srcfd));
        return -1;
    }
    int rc = lsk_fclonefileat((int)srcfd, dst_dirfd, dst, flags);
    sys1(SYS_close, srcfd);
    return rc;
}

int lsk_clonefile(const char *src, const char *dst, uint32_t flags) __asm__("_clonefile");
int lsk_clonefile(const char *src, const char *dst, uint32_t flags) {
    return lsk_clonefileat(-2 /* Darwin AT_FDCWD */, src, -2, dst, flags);
}

int lsk_mkfifoat(int dirfd, const char *path, unsigned int mode) __asm__("_mkfifoat");
int lsk_mkfifoat(int dirfd, const char *path, unsigned int mode) {
    char guest[LSK_PATH_MAX], mapped[LSK_PATH_MAX];
    long ret = lsk_copy_path(guest, path, sizeof(guest));
    if (ret < 0) {
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    const char *rpath = lsk_path_remap(guest, mapped, sizeof(mapped));
    int dfd = (guest[0] == '/') ? AT_FDCWD : translate_at_fd(dirfd);
    ret = sys4(SYS_mknodat, dfd, (long)rpath, (mode & 07777u) | 0010000u /* S_IFIFO */, 0);
    if (ret < 0) {
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    return 0;
}

int lsk_mkfifo(const char *path, unsigned int mode) __asm__("_mkfifo");
int lsk_mkfifo(const char *path, unsigned int mode) {
    return lsk_mkfifoat(-2 /* Darwin AT_FDCWD */, path, mode);
}

int lsk_chflags(const char *path, uint32_t flags) __asm__("_chflags");
int lsk_chflags(const char *path, uint32_t flags) {
    char guest[LSK_PATH_MAX], mapped[LSK_PATH_MAX];
    long ret = lsk_copy_path(guest, path, sizeof(guest));
    if (ret < 0) {
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    const char *rpath = lsk_path_remap(guest, mapped, sizeof(mapped));
    struct linux_stat64 lst;
    ret = sys4(SYS_newfstatat, AT_FDCWD, (long)rpath, (long)&lst, 0);
    if (ret < 0) {
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    if (flags & 0xffff0000u) {
        set_errno(1 /* EPERM */);
        return -1;
    }
    return 0;
}

int lsk_fchflags(int fd, uint32_t flags) __asm__("_fchflags");
int lsk_fchflags(int fd, uint32_t flags) {
    struct linux_stat64 lst;
    long ret = sys2(SYS_fstat, fd, (long)&lst);
    if (ret < 0) {
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    if (flags & 0xffff0000u) {
        set_errno(1 /* EPERM */);
        return -1;
    }
    return 0;
}

int lsk_getdtablesize(void) __asm__("_getdtablesize");
int lsk_getdtablesize(void) {
    struct darwin_rlimit rl;
    long ret = sys4(SYS_prlimit64, 0, 7 /* Linux RLIMIT_NOFILE */, 0, (long)&rl);
    if (ret < 0) return 1024;
    if (rl.rlim_cur > 0x7fffffffULL) return 0x7fffffff;
    return (int)rl.rlim_cur;
}

int lsk_proc_pidoriginatorinfo(int flavor, void *buffer, int buffersize) __asm__("_proc_pidoriginatorinfo");
int lsk_proc_pidoriginatorinfo(int flavor, void *buffer, int buffersize) {
    /* PROC_PIDORIGINATOR_UUID (1) & V2 (3): 16-byte uuid_t.
     * PROC_PIDORIGINATOR_PID_UUID (2): 16-byte uuid_t + 4-byte pid_t (20 bytes). */
    int needed = 0;
    if (flavor == 1 || flavor == 3) needed = 16;
    else if (flavor == 2) needed = 20;
    else {
        set_errno(22 /* EINVAL */);
        return -1;
    }
    if (!buffer || buffersize < needed) {
        set_errno(12 /* ENOMEM */);
        return -1;
    }
    uint8_t out[20];
    for (int i = 0; i < 20; i++) out[i] = 0;
    if (flavor == 2) {
        int32_t pid = (int32_t)sys0(SYS_getpid);
        __builtin_memcpy(out + 16, &pid, sizeof(pid));
    }
    long ret = lsk_copy_bytes(buffer, out, (size_t)needed);
    if (ret < 0) {
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    return needed;
}

int lsk_setuid(uint32_t uid) __asm__("_setuid");
int lsk_setuid(uint32_t uid) {
    if (uid == (uint32_t)sys0(SYS_getuid)) return 0;
    long ret = sys1(SYS_setuid, uid);
    if (ret < 0) {
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    return 0;
}

int lsk_setgid(uint32_t gid) __asm__("_setgid");
int lsk_setgid(uint32_t gid) {
    if (gid == (uint32_t)sys0(SYS_getgid)) return 0;
    long ret = sys1(SYS_setgid, gid);
    if (ret < 0) {
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    return 0;
}

int lsk_setgroups(int ngroups, const uint32_t *gidset) __asm__("_setgroups");
int lsk_setgroups(int ngroups, const uint32_t *gidset) {
    if (ngroups < 0 || ngroups > 16) {
        set_errno(22 /* EINVAL */);
        return -1;
    }
    uint32_t gids[16];
    if (ngroups > 0) {
        long r = lsk_copy_bytes(gids, gidset, (size_t)ngroups * sizeof(uint32_t));
        if (r < 0) {
            set_errno(linux_to_darwin_errno(r));
            return -1;
        }
    }
    long ret = sys2(SYS_setgroups, ngroups, ngroups > 0 ? (long)gids : 0);
    if (ret < 0) {
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    return 0;
}

int lsk_setpgid(int pid, int pgid) __asm__("_setpgid");
int lsk_setpgid(int pid, int pgid) {
    long ret = sys2(SYS_setpgid, pid, pgid);
    if (ret < 0) {
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    return 0;
}

int lsk_setsid(void) __asm__("_setsid");
int lsk_setsid(void) {
    long ret = sys0(SYS_setsid);
    if (ret < 0) {
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    return (int)ret;
}

int lsk_getpgrp(void) __asm__("_getpgrp");
int lsk_getpgrp(void) {
    return (int)sys1(SYS_getpgid, 0);
}

int lsk_chroot(const char *path) __asm__("_chroot");
int lsk_chroot(const char *path) {
    char guest[LSK_PATH_MAX];
    long ret = lsk_copy_path(guest, path, sizeof(guest));
    if (ret < 0) {
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    set_errno(1 /* EPERM */);
    return -1;
}

int lsk_execve(const char *path, char *const argv[], char *const envp[]) __asm__("_execve");
int lsk_execve(const char *path, char *const argv[], char *const envp[]) {
    (void)argv;
    (void)envp;
    char guest[LSK_PATH_MAX];
    long ret = lsk_copy_path(guest, path, sizeof(guest));
    if (ret < 0) {
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    set_errno(1 /* EPERM */);
    return -1;
}

int lsk_execve_m(const char *path, char *const argv[], char *const envp[]) __asm__("___execve");
int lsk_execve_m(const char *path, char *const argv[], char *const envp[]) {
    return lsk_execve(path, argv, envp);
}

/* ---------- Wave 14: last app-imported stubs ---------- */

/* Linux arm64 numbers (spelled out: a host <sys/syscall.h> may define SYS_*). */
#define LSK_SYS_getitimer   102
#define LSK_SYS_setitimer   103
#define LSK_SYS_setpriority 140
#define LSK_SYS_shmdt       197

/* Darwin LP64 timeval is {long tv_sec; int tv_usec;} padded to 16 bytes. */
struct lsk_darwin_itimerval {
    struct { int64_t tv_sec; int32_t tv_usec; int32_t pad; } it_interval, it_value;
};
struct lsk_linux_itimerval {
    struct { int64_t tv_sec; int64_t tv_usec; } it_interval, it_value;
};
_Static_assert(sizeof(struct lsk_darwin_itimerval) == 32, "Darwin itimerval is 32 bytes");
_Static_assert(sizeof(struct lsk_linux_itimerval) == 32, "Linux itimerval is 32 bytes");

static void lsk_itimer_to_darwin(struct lsk_darwin_itimerval *d, const struct lsk_linux_itimerval *l) {
    d->it_interval.tv_sec = l->it_interval.tv_sec;
    d->it_interval.tv_usec = (int32_t)l->it_interval.tv_usec;
    d->it_interval.pad = 0;
    d->it_value.tv_sec = l->it_value.tv_sec;
    d->it_value.tv_usec = (int32_t)l->it_value.tv_usec;
    d->it_value.pad = 0;
}

int lsk_getitimer(int which, struct lsk_darwin_itimerval *value) __asm__("_getitimer");
int lsk_getitimer(int which, struct lsk_darwin_itimerval *value) {
    if (!value) { set_errno(14 /* EFAULT */); return -1; }
    struct lsk_linux_itimerval l = {0};
    long ret = sys2(LSK_SYS_getitimer, which, (long)&l);
    if (ret < 0) { set_errno(linux_to_darwin_errno(ret)); return -1; }
    lsk_itimer_to_darwin(value, &l);
    return 0;
}

int lsk_setitimer(int which, const struct lsk_darwin_itimerval *value,
                  struct lsk_darwin_itimerval *ovalue) __asm__("_setitimer");
int lsk_setitimer(int which, const struct lsk_darwin_itimerval *value,
                  struct lsk_darwin_itimerval *ovalue) {
    struct lsk_linux_itimerval l = {0}, ol = {0};
    if (value) {
        if (value->it_interval.tv_usec < 0 || value->it_interval.tv_usec >= 1000000 ||
            value->it_value.tv_usec < 0 || value->it_value.tv_usec >= 1000000 ||
            value->it_interval.tv_sec < 0 || value->it_value.tv_sec < 0) {
            set_errno(22 /* EINVAL */);
            return -1;
        }
        l.it_interval.tv_sec = value->it_interval.tv_sec;
        l.it_interval.tv_usec = value->it_interval.tv_usec;
        l.it_value.tv_sec = value->it_value.tv_sec;
        l.it_value.tv_usec = value->it_value.tv_usec;
    }
    long ret = sys3(LSK_SYS_setitimer, which, (long)&l, (long)&ol);
    if (ret < 0) { set_errno(linux_to_darwin_errno(ret)); return -1; }
    if (ovalue) lsk_itimer_to_darwin(ovalue, &ol);
    return 0;
}

int lsk_setpriority(int which, uint32_t who, int prio) __asm__("_setpriority");
int lsk_setpriority(int which, uint32_t who, int prio) {
    /* Darwin-only classes (PRIO_DARWIN_THREAD/PROCESS/GPU/ROLE/GAME and
     * PRIO_DARWIN_BG) have no Linux equivalent; accept them as policy hints. */
    if (which >= 3 && which <= 7) return 0;
    if (which == 0x1000) return 0;
    if (which < 0 || which > 2) { set_errno(22 /* EINVAL */); return -1; }
    if (prio < -20) prio = -20;
    if (prio > 20) prio = 20;
    long ret = sys3(LSK_SYS_setpriority, which, (long)who, prio);
    if (ret < 0) { set_errno(linux_to_darwin_errno(ret)); return -1; }
    return 0;
}

int lsk_shmdt(const void *addr) __asm__("_shmdt");
int lsk_shmdt(const void *addr) {
    long ret = sys1(LSK_SYS_shmdt, (long)addr);
    if (ret < 0) { set_errno(linux_to_darwin_errno(ret)); return -1; }
    return 0;
}

/* quotactl(2): Android has no per-user quotas on the app data mount. */
int lsk_quotactl(const char *path, int cmd, int id, void *addr) __asm__("_quotactl");
int lsk_quotactl(const char *path, int cmd, int id, void *addr) {
    (void)path; (void)cmd; (void)id; (void)addr;
    iosw_gap("stub", "_quotactl", NULL, IOSW_GAP_CALLER());
    set_errno(45 /* ENOTSUP */);
    return -1;
}

int lsk_ledger(int cmd, void *arg1, void *arg2, void *arg3) __asm__("_ledger");
int lsk_ledger(int cmd, void *arg1, void *arg2, void *arg3) {
    (void)cmd; (void)arg1; (void)arg2; (void)arg3;
    iosw_gap("stub", "_ledger", NULL, IOSW_GAP_CALLER());
    set_errno(45 /* ENOTSUP */);
    return -1;
}

static int lsk_hex_nibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* Parse a UUID-ish hex string (dashes ignored) into 16 bytes. */
static int lsk_parse_uuid_hex(const char *s, long n, uint8_t out[16]) {
    int got = 0;
    for (long i = 0; i < n && got < 32; i++) {
        if (s[i] == '-') continue;
        int v = lsk_hex_nibble(s[i]);
        if (v < 0) break;
        if (got & 1) out[got / 2] |= (uint8_t)v;
        else out[got / 2] = (uint8_t)(v << 4);
        got++;
    }
    return got == 32;
}

static int lsk_read_small_file(const char *path, char *buf, long cap) {
    long fd = sys4(SYS_openat, AT_FDCWD, (long)path, 0x80000 /* O_CLOEXEC */, 0);
    if (fd < 0) return -1;
    long n;
    do { n = sys3(SYS_read, fd, (long)buf, cap); } while (n == -4 /* EINTR */);
    sys1(SYS_close, fd);
    return n < 0 ? -1 : (int)n;
}

/* gethostuuid(uuid, timeout): Security.framework keys some per-host state
 * on this. Android exposes no host UUID to apps; use machine-id when it is
 * readable, else the kernel boot_id (stable for the boot), else a constant. */
int lsk_gethostuuid(uint8_t *uuid, const void *timeout) __asm__("_gethostuuid");
int lsk_gethostuuid(uint8_t *uuid, const void *timeout) {
    (void)timeout;
    if (!uuid) { set_errno(14 /* EFAULT */); return -1; }
    static uint8_t cached[16];
    static int have;
    if (!have) {
        static const char *const paths[] = {
            "/etc/machine-id", "/proc/sys/kernel/random/boot_id",
        };
        char buf[64];
        uint8_t tmp[16];
        int ok = 0;
        for (unsigned i = 0; i < 2 && !ok; i++) {
            int n = lsk_read_small_file(paths[i], buf, sizeof(buf));
            if (n > 0) ok = lsk_parse_uuid_hex(buf, n, tmp);
        }
        if (!ok) {
            static const uint8_t fallback[16] = {
                0x69, 0x6f, 0x73, 0x77, 0x69, 0x6e, 0x65, 0x2d,
                0x68, 0x6f, 0x73, 0x74, 0x75, 0x75, 0x69, 0x64,
            };
            for (int i = 0; i < 16; i++) tmp[i] = fallback[i];
        }
        for (int i = 0; i < 16; i++) cached[i] = tmp[i];
        __atomic_store_n(&have, 1, __ATOMIC_RELEASE);
    }
    for (int i = 0; i < 16; i++) uuid[i] = cached[i];
    return 0;
}

/* XNU hands back a send right to the audit session port. There is no audit
 * subsystem here, and MACH_PORT_NULL is the documented result when auditing
 * is unavailable, which SystemConfiguration already handles. */
uint32_t lsk_audit_session_self(void) __asm__("_audit_session_self");
uint32_t lsk_audit_session_self(void) {
    return 0;
}

/* syscall(2): indirect BSD syscall. Only the side-effect-free identity calls
 * are routed; everything else fails with ENOSYS. */
int lsk_syscall(int number, ...) __asm__("_syscall");
int lsk_syscall(int number, ...) {
    switch (number) {
    case 20:  return (int)sys0(SYS_getpid);
    case 24:  return (int)sys0(SYS_getuid);
    case 25:  return (int)sys0(SYS_geteuid);
    case 39:  return (int)sys0(SYS_getppid);
    case 43:  return (int)sys0(SYS_getegid);
    case 47:  return (int)sys0(SYS_getgid);
    case 372: return (int)sys0(SYS_gettid); /* thread_selfid */
    default: {
        char gname[32];
        iosw_gap("syscall", iosw_gap_snum(gname, sizeof(gname), "syscall.", number), NULL, IOSW_GAP_CALLER());
        set_errno(78 /* ENOSYS */);
        return -1;
    }
    }
}
