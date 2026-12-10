#include "bsd_io.h"
#include "errno.h"
#include "libkernel_funcs.h"
#include "linux.h"

struct darwin_select_timeval { int64_t sec; int32_t usec, pad; };
struct linux_select_timespec { int64_t sec, nsec; };

/* FD_SET/FD_CLR/FD_ISSET ask this predicate before indexing the mask.
 * 23G90 uses libpthread's stack query, not an absolute descriptor limit:
 * a heap-backed extended set can legitimately contain bits above 1023. */
int lsk_check_fd_set(int fd, const void *set, int unlimited) __asm__("___darwin_check_fd_set_overflow");
int lsk_check_fd_set(int fd, const void *set, int unlimited) {
    enum { default_fd_count = 1024, default_set_bytes = default_fd_count / 8 };
    if (fd < 0) {
        static const char msg[] = "[lsk] FD_SET underflow\n";
        sys_write(2, msg, sizeof(msg) - 1);
        return 0;
    }
    if (fd < default_fd_count || unlimited || !g_kernel_funcs || g_kernel_funcs->version < 4 ||
        !g_kernel_funcs->stack_contains || !g_kernel_funcs->stack_contains(set, default_set_bytes))
        return 1;
    static const char msg[] = "[lsk] FD_SET overflow\n";
    sys_write(2, msg, sizeof(msg) - 1);
    return 0;
}

/* XNU copies ceil(nfds / 32) words of 32 bits; Linux copies 64-bit words.
 * In particular CFSocket actually allocates just four bytes for nfds=32.
 * Stage each requested set at Linux width and copy back only Darwin bytes. */
static long select_sets(int nfds, void *const guest[3], struct linux_select_timespec *timeout,
                        const void *sigarg) {
    size_t bytes = ((size_t)nfds + 31) / 32 * sizeof(uint32_t);
    size_t words = ((size_t)nfds + 63) / 64;
    if (!words || !(guest[0] || guest[1] || guest[2])) {
        long r;
        do r = sys6(SYS_pselect6, 0, 0, 0, 0, (long)timeout, (long)sigarg);
        while (r == -4 /* EINTR */ && !sigarg);
        return r;
    }

    uint64_t small[3 * 16]; /* The standard 1024 descriptors, no allocation. */
    uint64_t *storage = small;
    size_t size = 3 * words * sizeof(*storage);
    if (size > sizeof(small)) {
        storage = sys_mmap(0, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if ((long)storage < 0) return (long)storage;
    }

    uint64_t *sets[3] = {0};
    long ret = 0;
    int highest = -1;
    for (int i = 0; i < 3; i++) {
        if (!guest[i]) continue;
        uint64_t *set = sets[i] = storage + i * words;
        set[words - 1] = 0;
        ret = lsk_copy_bytes(set, guest[i], bytes);
        if (ret < 0) goto out;
        if (nfds % 64) set[words - 1] &= (UINT64_C(1) << (nfds % 64)) - 1;
        for (size_t j = words; j > 0; j--) {
            if (!set[j - 1]) continue;
            int fd = (int)((j - 1) * 64) + 63 - __builtin_clzll(set[j - 1]);
            if (fd > highest) highest = fd;
            break;
        }
    }
    /* Linux ignores bits above its allocated fd table. Validate the highest
     * requested descriptor, then pselect6 checks holes below it for EBADF. */
    if (highest >= 0) {
        ret = sys3(SYS_fcntl, highest, 1 /* F_GETFD */, 0);
        if (ret < 0) goto out;
    }
    /* pselect6 leaves the sets untouched on EINTR and writes the remaining
     * time back, so a park signal (invisible on XNU) just restarts it. */
    do {
        ret = sys6(SYS_pselect6, highest + 1, (long)sets[0], (long)sets[1], (long)sets[2],
                   (long)timeout, (long)sigarg);
    } while (ret == -4 /* EINTR */ && !sigarg);
    if (ret >= 0) {
        for (int i = 0; i < 3; i++) {
            if (!guest[i]) continue;
            long err = lsk_copy_bytes(guest[i], sets[i], bytes);
            if (err < 0) { ret = err; break; }
        }
    }
out:
    if (storage != small) sys_munmap(storage, size);
    return ret;
}

static int darwin_select(int nfds, void *readfds, void *writefds, void *exceptfds,
                         const struct darwin_select_timeval *tv) {
    long ret = -22; /* EINVAL */
    struct linux_select_timespec ts;
    if (nfds >= 0) {
        if (tv) {
            struct darwin_select_timeval in;
            ret = lsk_copy_bytes(&in, tv, sizeof(in));
            if (ret < 0) goto out;
            if (in.sec < 0 || in.usec < 0 || in.usec >= 1000000) { ret = -22; goto out; }
            ts = (struct linux_select_timespec){in.sec, (int64_t)in.usec * 1000};
        }
        void *sets[3] = {readfds, writefds, exceptfds};
        ret = select_sets(nfds, sets, tv ? &ts : NULL, NULL);
    }
out:
    if (ret >= 0) return (int)ret;
    set_errno(linux_to_darwin_errno(ret));
    return -1;
}

/* Darwin signal number -> Linux (arm64). Matches thread.c k_d2l_sig. */
static const uint8_t select_d2l_sig[32] = {
    0, 1, 2, 3, 4, 5, 6, 0 /*EMT*/, 8, 9, 7 /*BUS*/, 11, 31 /*SYS*/, 13, 14, 15,
    23 /*URG*/, 19 /*STOP*/, 20 /*TSTP*/, 18 /*CONT*/, 17 /*CHLD*/, 21, 22, 29 /*IO*/,
    24, 25, 26, 27, 28 /*WINCH*/, 0 /*INFO*/, 10 /*USR1*/, 12 /*USR2*/
};

#define SELECT_SIG_NEVER_BLOCK \
    ((1ULL<<(3-1))|(1ULL<<(4-1))|(1ULL<<(5-1))|(1ULL<<(7-1))| \
     (1ULL<<(8-1))|(1ULL<<(11-1))|(1ULL<<(12-1))|(1ULL<<(31-1)))

static uint64_t select_darwin_sigset_to_linux(uint32_t d) {
    uint64_t l = 0;
    for (int i = 1; i < 32; i++) {
        if ((d & (1u << (i - 1))) && select_d2l_sig[i])
            l |= 1ULL << (select_d2l_sig[i] - 1);
    }
    return l & ~SELECT_SIG_NEVER_BLOCK;
}

struct linux_pselect6_sigarg {
    const uint64_t *sigmask;
    size_t          sigsetsize;
};

static int darwin_pselect(int nfds, void *readfds, void *writefds, void *exceptfds,
                          const struct linux_select_timespec *timeout,
                          const uint32_t *sigmask) {
    long ret = -22; /* EINVAL */
    struct linux_select_timespec ts;
    uint64_t lmask = 0;
    struct linux_pselect6_sigarg sa = { &lmask, sizeof(lmask) };
    if (nfds >= 0) {
        if (timeout) {
            ret = lsk_copy_bytes(&ts, timeout, sizeof(ts));
            if (ret < 0) goto out;
            if (ts.sec < 0 || ts.nsec < 0 || ts.nsec >= 1000000000) { ret = -22; goto out; }
        }
        if (sigmask) {
            uint32_t dmask = 0;
            ret = lsk_copy_bytes(&dmask, sigmask, sizeof(dmask));
            if (ret < 0) goto out;
            lmask = select_darwin_sigset_to_linux(dmask);
        }
        void *sets[3] = {readfds, writefds, exceptfds};
        ret = select_sets(nfds, sets, timeout ? &ts : NULL, sigmask ? &sa : NULL);
    }
out:
    if (ret >= 0) return (int)ret;
    set_errno(linux_to_darwin_errno(ret));
    return -1;
}

/* 23G90 _select has a public FD_SETSIZE check; $DARWIN_EXTSN and the raw
 * __select entry at the same DSC address omit it. Preserve both spellings. */
#define SELECT_ENTRY(name, symbol, limit) \
    int name(int, void *, void *, void *, const struct darwin_select_timeval *) __asm__(symbol); \
    int name(int n, void *r, void *w, void *e, const struct darwin_select_timeval *t) { \
        if ((limit) && n > 1024) { set_errno(22); return -1; } \
        return darwin_select(n, r, w, e, t); \
    }

SELECT_ENTRY(lsk_select, "_select", 1)
SELECT_ENTRY(lsk_select_nocancel, "_select$NOCANCEL", 1)
SELECT_ENTRY(lsk_select_ext, "_select$DARWIN_EXTSN", 0)
SELECT_ENTRY(lsk_select_ext_nocancel, "_select$DARWIN_EXTSN$NOCANCEL", 0)
SELECT_ENTRY(lsk_select_m, "___select", 0)
SELECT_ENTRY(lsk_select_nocancel_m, "___select_nocancel", 0)

#define PSELECT_ENTRY(name, symbol, limit) \
    int name(int, void *, void *, void *, const struct linux_select_timespec *, const uint32_t *) __asm__(symbol); \
    int name(int n, void *r, void *w, void *e, const struct linux_select_timespec *t, const uint32_t *m) { \
        if ((limit) && n > 1024) { set_errno(22); return -1; } \
        return darwin_pselect(n, r, w, e, t, m); \
    }

PSELECT_ENTRY(lsk_pselect, "_pselect", 1)
PSELECT_ENTRY(lsk_pselect_nocancel, "_pselect$NOCANCEL", 1)
PSELECT_ENTRY(lsk_pselect_ext, "_pselect$DARWIN_EXTSN", 0)
PSELECT_ENTRY(lsk_pselect_ext_nocancel, "_pselect$DARWIN_EXTSN$NOCANCEL", 0)
PSELECT_ENTRY(lsk_pselect_m, "___pselect", 0)
PSELECT_ENTRY(lsk_pselect_nocancel_m, "___pselect_nocancel", 0)
