/* tuikb_lock.c - serialize TUIKBGraphSerialization's decoded-object
 * cache (task 067 lane 05-dict).
 *
 * objectForOffset: reads and writes the _deserializationCache
 * NSMutableDictionary (ivar +80) while decoding nested offsets.
 * This guard is independent of task 067's MADV_ZERO fix.
 *
 * The guard swizzles objectForOffset: to a wrapper that takes a
 * recursive lock around the original IMP. Recursive, because the
 * decode is a deep recursion: objectForOffset: calls itself (and
 * the ref/array helpers that call it) for nested offsets, so the
 * same thread re-enters the wrapper on every nested object. The
 * lock is taken only at the outermost entry (depth 0) and released
 * when the outermost call returns; nested entries just bump the
 * depth. That keeps the whole decode of one graph atomic with
 * respect to a second thread decoding the same graph, while a
 * single thread's recursion never blocks on itself.
 *
 * Threading: the decode runs on the main thread (keyboard
 * presentation) and on the keyboard-layout background queue
 * (TextInput preload). The lock serializes those two. The lock
 * owner is the Linux thread id, so two different threads can
 * never both hold it, and the same thread can re-enter freely.
 *
 * Freestanding C11, no libc, no malloc, no __thread. Follows the
 * CADisplayLink swizzle pattern in cadisplay.c (dlsym via the
 * dyld gAPIs, PAC-sign the replacement IMP, all-or-nothing
 * install, env kill-switch). No function-pointer tables in static
 * data: the runtime functions are resolved once at install time
 * into individual statics.
 *
 * No em dashes are used in this file.
 */
#include "tuikb_lock.h"

#if !defined(TUIKB_LOCK_HOST_TEST) && defined(__aarch64__)
#include "linux.h"
extern const char *lsk_getenv(const char *name);
#endif

/* dyld4::gAPIs in libdyld (__TPRO_CONST), pinned 23G90 cache.
 * Same addresses snapshot.c, carender.c and cadisplay.c use. */
#define TUIKB_GAPIS_ADDR         0x1ec954040ULL
#define TUIKB_GAPIS_OBJ_DISC     0x63faULL
#define TUIKB_SLOT_DLSYM         16ULL
#define TUIKB_DIV_DLSYM          0x839dULL

/* Runtime functions, resolved once at install time. */
static void *(*tuikb_p_objc_getClass)(const char *);
static void *(*tuikb_p_sel_registerName)(const char *);
static void *(*tuikb_p_class_getInstanceMethod)(void *, void *);
static void *(*tuikb_p_method_setImplementation)(void *, void *);
static void *(*tuikb_p_method_getImplementation)(void *);

/* The original objectForOffset: IMP, saved at install time. The
 * wrapper calls through it. Signature: (self, _cmd, cursor) -> id,
 * where cursor is a pointer to the graph reader state (the offset
 * int lives at [cursor]). */
typedef void *(*tuikb_decode_imp)(void *, void *, void *);
static tuikb_decode_imp tuikb_orig_objectForOffset;

enum { TUIKB_IDLE, TUIKB_INSTALLING, TUIKB_INSTALLED };
static int g_tuikb_install_state;
static const char *g_tuikb_last_issue; /* Only accessed by the installer. */
static void *g_tuikb_class;

/* Statistics. */
static uint64_t g_tuikb_calls;
static uint64_t g_tuikb_recursive;
static uint64_t g_tuikb_contended;
static uint64_t g_tuikb_max_depth;

#ifdef TUIKB_LOCK_HOST_TEST
static const tuikb_ops_t *g_tuikb_ops;
static int g_tuikb_enabled = 1;
#endif

/* ------------------------------------------------------------------ */
/* Logging                                                              */
/* ------------------------------------------------------------------ */

static size_t tuikb_strlen(const char *s) {
    size_t n = 0;
    while (s && s[n]) n++;
    return n;
}

static void tuikb_log(const char *s) {
    size_t n;
    if (!s) return;
    n = tuikb_strlen(s);
    if (n == 0) return;
#ifdef TUIKB_LOCK_HOST_TEST
    if (g_tuikb_ops && g_tuikb_ops->log_fn) g_tuikb_ops->log_fn(s, n);
#elif defined(__aarch64__)
    (void)sys_write(2, s, n);
#else
    /* Plain host build: the module is never exercised on host
     * outside the host test. */
#endif
}

/* ------------------------------------------------------------------ */
/* dlsym / PAC signing (cadisplay.c pattern)                            */
/* ------------------------------------------------------------------ */

static void *tuikb_sign_fn(void *p) {
    if (!p) return NULL;
#if defined(__aarch64__) && !defined(TUIKB_LOCK_HOST_TEST)
    uint64_t v = (uint64_t)p;
    __asm__ volatile(
        "xpaci %0\n"
        "paciza %0\n"
        : "+r"(v)
    );
    return (void *)v;
#else
    return p;
#endif
}

#if defined(__aarch64__) && !defined(TUIKB_LOCK_HOST_TEST)
static __attribute__((noinline)) void *tuikb_gapis_call2(uint64_t slot, uint64_t div,
                                                         uint64_t arg1, uint64_t arg2) {
    uint64_t obj = *(volatile uint64_t *)TUIKB_GAPIS_ADDR;
    uint64_t vt;
    uint64_t obj_div;
    uint64_t slot_addr;
    uint64_t fn;
    uint64_t fn_div;
    if (!obj) return NULL;
    vt = *(volatile uint64_t *)obj;
    obj_div = (obj & 0x0000ffffffffffffULL) | (TUIKB_GAPIS_OBJ_DISC << 48);
    __asm__ volatile("autda %0, %1" : "+r"(vt) : "r"(obj_div));
    slot_addr = vt + slot * 8ULL;
    fn = *(volatile uint64_t *)slot_addr;
    fn_div = (slot_addr & 0x0000ffffffffffffULL) | (div << 48);

    register uint64_t x0 __asm__("x0") = obj;
    register uint64_t x1 __asm__("x1") = arg1;
    register uint64_t x2 __asm__("x2") = arg2;
    register uint64_t x16 __asm__("x16") = fn;
    register uint64_t x17 __asm__("x17") = fn_div;
    __asm__ volatile(
        "blraa x16, x17"
        : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x16), "+r"(x17)
        :
        : "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11",
          "x12", "x13", "x14", "x15", "x30",
          "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7",
          "v16", "v17", "v18", "v19", "v20", "v21", "v22", "v23",
          "v24", "v25", "v26", "v27", "v28", "v29", "v30", "v31",
          "cc", "memory"
    );
    return (void *)x0;
}
#endif

static void *tuikb_dlsym(const char *name) {
    if (!name) return NULL;
#ifdef TUIKB_LOCK_HOST_TEST
    if (g_tuikb_ops && g_tuikb_ops->dlsym_fn) return g_tuikb_ops->dlsym_fn(name);
    return NULL;
#elif defined(__aarch64__)
    return tuikb_gapis_call2(TUIKB_SLOT_DLSYM, TUIKB_DIV_DLSYM,
                             (uint64_t)(intptr_t)-2 /* RTLD_DEFAULT */, (uint64_t)name);
#else
    return NULL;
#endif
}

static const char *tuikb_getenv(const char *name) {
    if (!name) return NULL;
#ifdef TUIKB_LOCK_HOST_TEST
    if (g_tuikb_ops && g_tuikb_ops->getenv_fn) return g_tuikb_ops->getenv_fn(name);
    return NULL;
#elif defined(__aarch64__)
    return lsk_getenv(name);
#else
    return NULL;
#endif
}

/* ------------------------------------------------------------------ */
/* Recursive lock                                                       */
/*                                                                      */
/* A tiny recursive mutex built on a single atomic 32-bit futex word:  */
/*   0                   = free                                         */
/*   tid                 = held by tid, no sleeping waiters             */
/*   tid | WAITERS_BIT   = held by tid, one or more waiters may sleep   */
/*                                                                      */
/* Keeping owner TID and waiter state in one atomic word eliminates    */
/* the split-word race where a releasing thread's store to a separate  */
/* futex word could clobber a new owner's state. Recursion depth is    */
/* touched only by the current owner.                                  */
/* ------------------------------------------------------------------ */

#define TUIKB_FUTEX_WAITERS  0x80000000u
#define TUIKB_FUTEX_TID_MASK 0x7fffffffu

static volatile int g_tuikb_lock_state;    /* 0 = free, else tid | waiters */
static int g_tuikb_lock_depth;             /* recursion depth, owner only */

static long tuikb_tid(void) {
#ifdef TUIKB_LOCK_HOST_TEST
    if (g_tuikb_ops && g_tuikb_ops->tid_fn) return g_tuikb_ops->tid_fn();
    return 0;
#elif defined(__aarch64__)
    return sys0(SYS_gettid);
#else
    return 0;
#endif
}

static uint32_t tuikb_tid_u32(void) {
    uint32_t tid = (uint32_t)tuikb_tid() & TUIKB_FUTEX_TID_MASK;
    return tid ? tid : 1u;
}

static void tuikb_futex_wait(volatile int *addr, int val) {
#ifdef TUIKB_LOCK_HOST_TEST
    if (g_tuikb_ops && g_tuikb_ops->futex_wait_fn) {
        g_tuikb_ops->futex_wait_fn(addr, val);
        return;
    }
#elif defined(__aarch64__)
    sys4(SYS_futex, (long)addr, FUTEX_WAIT_PRIVATE, (long)val, 0);
#endif
}

static void tuikb_futex_wake(volatile int *addr, int count) {
#ifdef TUIKB_LOCK_HOST_TEST
    if (g_tuikb_ops && g_tuikb_ops->futex_wake_fn) {
        g_tuikb_ops->futex_wake_fn(addr, count);
        return;
    }
#elif defined(__aarch64__)
    sys3(SYS_futex, (long)addr, FUTEX_WAKE_PRIVATE, (long)count);
#endif
}

static int tuikb_lock_acquire(void) {
    uint32_t tid = tuikb_tid_u32();
    uint32_t cur;
    int expected;
    int spins;
    int waited = 0;

    /* Fast path: we already own it (recursion). Returns 1 so the
     * caller can count the re-entry. */
    cur = (uint32_t)__atomic_load_n(&g_tuikb_lock_state, __ATOMIC_RELAXED);
    if ((cur & TUIKB_FUTEX_TID_MASK) == tid) {
        g_tuikb_lock_depth++;
        return 1;
    }

    /* Uncontended fast path: 0 -> tid. */
    expected = 0;
    if (__atomic_compare_exchange_n(&g_tuikb_lock_state, &expected, (int)tid,
                                    0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
        g_tuikb_lock_depth = 1;
        return 0;
    }

    /* Contended path: brief spin, then set WAITERS bit and futex-sleep. */
    spins = 0;
    for (;;) {
        cur = (uint32_t)__atomic_load_n(&g_tuikb_lock_state, __ATOMIC_RELAXED);
        if (cur == 0u) {
            uint32_t desired = waited ? (tid | TUIKB_FUTEX_WAITERS) : tid;
            expected = 0;
            if (__atomic_compare_exchange_n(&g_tuikb_lock_state, &expected, (int)desired,
                                            0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
                g_tuikb_lock_depth = 1;
                return 0;
            }
            continue;
        }
        if (spins < 100) {
            /* Brief spin: the holder is decoding one graph, which
             * is short. No pause instruction is available in
             * freestanding C; the loop itself is the backoff. */
            spins++;
            continue;
        }
        uint32_t with_waiters = cur | TUIKB_FUTEX_WAITERS;
        if (cur != with_waiters) {
            expected = (int)cur;
            if (!__atomic_compare_exchange_n(&g_tuikb_lock_state, &expected,
                                             (int)with_waiters, 0,
                                             __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
                continue;
            }
        }
        __atomic_fetch_add(&g_tuikb_contended, 1, __ATOMIC_RELAXED);
        waited = 1;
        tuikb_futex_wait(&g_tuikb_lock_state, (int)with_waiters);
        spins = 0;
    }
}

static void tuikb_lock_release(void) {
    uint32_t tid = tuikb_tid_u32();
    uint32_t cur = (uint32_t)__atomic_load_n(&g_tuikb_lock_state, __ATOMIC_RELAXED);
    int expected;
    if ((cur & TUIKB_FUTEX_TID_MASK) != tid) {
        /* Not the owner: a release without an acquire. Never
         * happens in the wrapper; log and ignore rather than
         * corrupting the lock. */
        tuikb_log("[tuikb] lock release by non-owner\n");
        return;
    }
    g_tuikb_lock_depth--;
    if (g_tuikb_lock_depth > 0) return;
    /* Outermost release: fast path when no waiters bit is set. */
    g_tuikb_lock_depth = 0;
    expected = (int)tid;
    if (__atomic_compare_exchange_n(&g_tuikb_lock_state, &expected, 0,
                                    0, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
        return;
    }
    /* Waiters bit was set: release to 0 and wake one sleeper. */
    __atomic_store_n(&g_tuikb_lock_state, 0, __ATOMIC_RELEASE);
    tuikb_futex_wake(&g_tuikb_lock_state, 1);
}

/* ------------------------------------------------------------------ */
/* Wrapper                                                              */
/* ------------------------------------------------------------------ */

/* The swizzled IMP for -[TUIKBGraphSerialization objectForOffset:].
 * Takes the recursive lock, calls the original IMP, releases the
 * lock, returns the decoded object. The lock serializes whole
 * decodes (the outermost call) across threads; nested calls on
 * the same thread re-enter without blocking. */
static void *tuikb_hook_objectForOffset(void *self, void *sel, void *cursor) {
    void *result;
    int reentered;
    tuikb_decode_imp original = __atomic_load_n(&tuikb_orig_objectForOffset, __ATOMIC_ACQUIRE);
    if (!original) return NULL;
#ifdef TUIKB_LOCK_HOST_TEST
    if (!g_tuikb_enabled) return original(self, sel, cursor);
#endif
    reentered = tuikb_lock_acquire();
    g_tuikb_calls++;
    if (reentered) g_tuikb_recursive++;
    if ((uint64_t)g_tuikb_lock_depth > g_tuikb_max_depth)
        g_tuikb_max_depth = (uint64_t)g_tuikb_lock_depth;
    result = original(self, sel, cursor);
    tuikb_lock_release();
    return result;
}

/* ------------------------------------------------------------------ */
/* Install                                                              */
/* ------------------------------------------------------------------ */

static int tuikb_defer_install(const char *issue) {
    if (g_tuikb_last_issue != issue) {
        g_tuikb_last_issue = issue;
        tuikb_log(issue);
    }
    return -1;
}

static int tuikb_try_install(void) {
    const char *off;
    void *cls;
    void *sel;
    void *m;
    void *orig;
    void *wrapper;
    off = tuikb_getenv("IOSWINE_NO_TUIKB_LOCK");
    if (off && off[0] == '1' && off[1] == '\0')
        return tuikb_defer_install("[tuikb] hooks disabled by IOSWINE_NO_TUIKB_LOCK=1\n");

    /* Until TextInputUI is loaded, a retry only needs the class lookup. */
    if (!tuikb_p_objc_getClass)
        tuikb_p_objc_getClass = (void *(*)(const char *))tuikb_sign_fn(tuikb_dlsym("objc_getClass"));
    if (!tuikb_p_objc_getClass)
        return tuikb_defer_install("[tuikb] objc_getClass unavailable\n");
    cls = tuikb_p_objc_getClass("TUIKBGraphSerialization");
    if (!cls) return tuikb_defer_install("[tuikb] waiting for TUIKBGraphSerialization\n");

    tuikb_p_sel_registerName = (void *(*)(const char *))tuikb_sign_fn(tuikb_dlsym("sel_registerName"));
    tuikb_p_class_getInstanceMethod = (void *(*)(void *, void *))tuikb_sign_fn(tuikb_dlsym("class_getInstanceMethod"));
    tuikb_p_method_setImplementation = (void *(*)(void *, void *))tuikb_sign_fn(tuikb_dlsym("method_setImplementation"));
    tuikb_p_method_getImplementation = (void *(*)(void *))tuikb_sign_fn(tuikb_dlsym("method_getImplementation"));
    if (!tuikb_p_sel_registerName || !tuikb_p_class_getInstanceMethod ||
        !tuikb_p_method_setImplementation || !tuikb_p_method_getImplementation)
        return tuikb_defer_install("[tuikb] hooks unavailable (missing runtime symbols)\n");
    sel = tuikb_p_sel_registerName("objectForOffset:");
    if (!sel) return tuikb_defer_install("[tuikb] objectForOffset: selector missing\n");
    m = tuikb_p_class_getInstanceMethod(cls, sel);
    if (!m) return tuikb_defer_install("[tuikb] objectForOffset: method missing\n");
    orig = tuikb_sign_fn(tuikb_p_method_getImplementation(m));
    wrapper = tuikb_sign_fn((void *)tuikb_hook_objectForOffset);
    if (!orig || orig == wrapper)
        return tuikb_defer_install("[tuikb] objectForOffset: no original IMP\n");

    /* Dispatch can reach the wrapper before the setter returns. */
    __atomic_store_n(&tuikb_orig_objectForOffset, (tuikb_decode_imp)orig, __ATOMIC_RELEASE);
    /* If another hook won the interval between lookup and swap, keep
     * the IMP we actually displaced in the chain. */
    void *previous = tuikb_sign_fn(tuikb_p_method_setImplementation(m, wrapper));
    if (previous && previous != orig && previous != wrapper)
        __atomic_store_n(&tuikb_orig_objectForOffset, (tuikb_decode_imp)previous, __ATOMIC_RELEASE);
    g_tuikb_class = cls;
    tuikb_log("[tuikb] objectForOffset: hooks installed\n");
    return 0;
}

int tuikb_lock_install_hooks(void) {
    /* Runtime lookups and the swizzle itself can re-enter IPC. Never wait
     * for an installer: it might be us or need a lock the caller holds. */
    int state = TUIKB_IDLE;
    if (!__atomic_compare_exchange_n(&g_tuikb_install_state, &state, TUIKB_INSTALLING,
                                     0, __ATOMIC_ACQUIRE, __ATOMIC_ACQUIRE))
        return state == TUIKB_INSTALLED ? 0 : -1;

    int result = tuikb_try_install();
    __atomic_store_n(&g_tuikb_install_state, result == 0 ? TUIKB_INSTALLED : TUIKB_IDLE,
                     __ATOMIC_RELEASE);
    return result;
}

void tuikb_lock_stats(tuikb_lock_stats_t *out) {
    if (!out) return;
    out->installs = __atomic_load_n(&g_tuikb_install_state, __ATOMIC_ACQUIRE) == TUIKB_INSTALLED;
    out->calls = g_tuikb_calls;
    out->recursive = g_tuikb_recursive;
    out->contended = __atomic_load_n(&g_tuikb_contended, __ATOMIC_RELAXED);
    out->max_depth = g_tuikb_max_depth;
}

#ifdef TUIKB_LOCK_HOST_TEST
void tuikb_lock_test_configure(const tuikb_ops_t *ops) {
    g_tuikb_ops = ops;
    g_tuikb_enabled = 1;
    g_tuikb_install_state = TUIKB_IDLE;
    g_tuikb_last_issue = NULL;
    g_tuikb_class = NULL;
    tuikb_orig_objectForOffset = NULL;
    g_tuikb_calls = 0;
    g_tuikb_recursive = 0;
    g_tuikb_contended = 0;
    g_tuikb_max_depth = 0;
    g_tuikb_lock_state = 0;
    g_tuikb_lock_depth = 0;
    tuikb_p_objc_getClass = NULL;
    tuikb_p_sel_registerName = NULL;
    tuikb_p_class_getInstanceMethod = NULL;
    tuikb_p_method_setImplementation = NULL;
    tuikb_p_method_getImplementation = NULL;
}

void tuikb_lock_test_reset(void) {
    tuikb_lock_test_configure(g_tuikb_ops);
}

void *tuikb_lock_test_imp(void) {
    void *sel;
    void *m;
    if (__atomic_load_n(&g_tuikb_install_state, __ATOMIC_ACQUIRE) != TUIKB_INSTALLED) return NULL;
    if (!tuikb_p_sel_registerName) return NULL;
    sel = tuikb_p_sel_registerName("objectForOffset:");
    if (!sel || !g_tuikb_class) return NULL;
    if (!tuikb_p_class_getInstanceMethod) return NULL;
    m = tuikb_p_class_getInstanceMethod(g_tuikb_class, sel);
    if (!m) return NULL;
    if (!tuikb_p_method_getImplementation) return NULL;
    return tuikb_p_method_getImplementation(m);
}

void tuikb_lock_test_set_enabled(int enabled) {
    g_tuikb_enabled = enabled ? 1 : 0;
}
#endif
