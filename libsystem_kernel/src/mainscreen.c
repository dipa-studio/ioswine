/*
 * mainscreen.c - hook for +[UIScreen mainScreen] (ioswine 067 lane 06).
 *
 * +[UIScreen mainScreen] throws when +[UIScreen screens] is empty.
 * UIKit can register its initial screen independently of FrontBoard,
 * even when the render server enumerates zero CA displays. If a screen is already present,
 * there is nothing to wait for. Otherwise allow bounded time for the
 * workspace handshake and for UIKit to process its scene-create callout.
 * A queued scene is not proof that UIKit has registered the screen.
 * Always leave screen selection and the final timeout behavior to UIKit.
 *
 * Freestanding C11, no libc, no malloc, no __thread. No
 * function-pointer tables in static data: the runtime functions
 * are resolved once at install time into individual statics, the
 * same pattern snapshot.c, carender.c, cadisplay.c and keyboard.c
 * use. No em dashes are used in this file.
 */
#include "mainscreen.h"

#ifdef MAINSCREEN_HOST_TEST
#include <time.h>
#include <unistd.h>
#endif

#if !defined(MAINSCREEN_HOST_TEST) && defined(__aarch64__)
#include "linux.h"
extern const char *lsk_getenv(const char *name);
extern int fakeboard_scene_state(void);
extern int fakeboard_is_inited(void);
#endif

/* Scene state value meaning "no scene queued yet"
 * (fakeboard.h FB_SCENE_NONE, 0). */
#define MS_SCENE_NONE 0

/* Wait budgets (milliseconds). The scene wait matches the
 * query_displays 5 s deadline; the screens settle is a short
 * grace for the app to process the delivered scene-create. */
#define MS_WAIT_SCENE_MS 5000u
#define MS_WAIT_SCREENS_MS 500u
#define MS_POLL_MS 10u

/* dyld4::gAPIs in libdyld (__TPRO_CONST), pinned 23G90 cache.
 * Same addresses cadisplay.c and snapshot.c use. */
#define MS_GAPIS_ADDR 0x1ec954040ULL
#define MS_GAPIS_OBJ_DISC 0x63faULL
#define MS_SLOT_DLSYM 16ULL
#define MS_DIV_DLSYM 0x839dULL

/* ------------------------------------------------------------------ */
/* Resolved runtime functions (individual statics, no tables)          */
/* ------------------------------------------------------------------ */

static void *(*ms_objc_getClass)(const char *name);
static void *(*ms_sel_registerName)(const char *name);
static void *(*ms_class_getClassMethod)(void *cls, void *sel);
static void *(*ms_method_setImplementation)(void *method, void *imp);
static void *ms_objc_msgSend;
static void *ms_orig_mainScreen;
static void *ms_uiscreen_class;
static void *ms_sel_mainScreen;
static void *ms_sel_screens;
static void *ms_sel_count;
static int ms_hooks_installed;
static int ms_syms_resolved;
static int ms_boot_wait_logged;

#ifdef MAINSCREEN_HOST_TEST
static const ms_ops_t *ms_ops;
#endif

/* ------------------------------------------------------------------ */
/* Small helpers                                                       */
/* ------------------------------------------------------------------ */

/* PAC-sign a function pointer for an authenticated call (device
 * aarch64 only; identity on host). Same as cdl_sign_fn /
 * kb_sign_fn. */
static void *ms_sign_fn(void *p) {
    if (!p) return NULL;
#if defined(__aarch64__) && !defined(MAINSCREEN_HOST_TEST)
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

/* dlsym through dyld4::gAPIs on device (same call2 pattern
 * cadisplay.c uses); the test ops table on host. */
#if defined(__aarch64__) && !defined(MAINSCREEN_HOST_TEST)
static __attribute__((noinline)) void *ms_gapis_call2(uint64_t slot, uint64_t div,
                                                       uint64_t arg1, uint64_t arg2) {
    uint64_t obj = *(volatile uint64_t *)MS_GAPIS_ADDR;
    uint64_t vt;
    uint64_t obj_div;
    uint64_t slot_addr;
    uint64_t fn;
    uint64_t fn_div;
    if (!obj) return NULL;
    vt = *(volatile uint64_t *)obj;
    obj_div = (obj & 0x0000ffffffffffffULL) | (MS_GAPIS_OBJ_DISC << 48);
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

static void *ms_dlsym(const char *name) {
    if (!name) return NULL;
#ifdef MAINSCREEN_HOST_TEST
    if (ms_ops && ms_ops->dlsym_fn) return ms_ops->dlsym_fn(name);
    return NULL;
#elif defined(__aarch64__)
    return ms_gapis_call2(MS_SLOT_DLSYM, MS_DIV_DLSYM,
                          (uint64_t)(intptr_t)-2 /* RTLD_DEFAULT */, (uint64_t)name);
#else
    return NULL;
#endif
}

static const char *ms_getenv(const char *name) {
    if (!name) return NULL;
#ifdef MAINSCREEN_HOST_TEST
    if (ms_ops && ms_ops->getenv_fn) return ms_ops->getenv_fn(name);
    return NULL;
#elif defined(__aarch64__)
    return lsk_getenv(name);
#else
    return NULL;
#endif
}

static void ms_log(const char *s) {
    size_t n = 0;
    if (!s) return;
#ifdef MAINSCREEN_HOST_TEST
    while (s[n]) n++;
    if (ms_ops && ms_ops->log_fn) ms_ops->log_fn(s, n);
#else
#if defined(__aarch64__)
    while (s[n]) n++;
    sys_write(2, s, n);
#else
    (void)n;
#endif
#endif
}

static void ms_sleep_ms(uint32_t ms) {
#ifdef MAINSCREEN_HOST_TEST
    if (ms_ops && ms_ops->sleep_ms_fn) ms_ops->sleep_ms_fn(ms);
#else
#if defined(__aarch64__)
    struct {
        long s;
        long ns;
    } ts;
    ts.s = (long)(ms / 1000u);
    ts.ns = (long)(ms % 1000u) * 1000000L;
    sys2(SYS_nanosleep, (long)&ts, 0);
#else
    (void)ms;
#endif
#endif
}

static uint64_t ms_now_ns(void) {
#ifdef MAINSCREEN_HOST_TEST
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
#elif defined(__aarch64__)
    int64_t ts[2] = { 0, 0 };
    if (sys2(SYS_clock_gettime, 1 /* CLOCK_MONOTONIC */, (long)ts) < 0) return 0;
    return (uint64_t)ts[0] * 1000000000ULL + (uint64_t)ts[1];
#else
    return 0;
#endif
}

static uint64_t ms_tid(void) {
#ifdef MAINSCREEN_HOST_TEST
    long pid = (long)getpid();
    return pid > 0 ? (uint64_t)pid : 0;
#elif defined(__aarch64__)
    long tid = sys0(SYS_gettid);
    return tid > 0 ? (uint64_t)tid : 0;
#else
    return 0;
#endif
}

static void ms_buf_add(char *buf, size_t *n, size_t cap, const char *s) {
    while (s && *s && *n + 1 < cap) buf[(*n)++] = *s++;
}

static void ms_buf_u64(char *buf, size_t *n, size_t cap, uint64_t v) {
    char tmp[24];
    size_t k = 0;
    if (v == 0) {
        if (*n + 1 < cap) buf[(*n)++] = '0';
        return;
    }
    while (v > 0 && k < sizeof(tmp)) {
        tmp[k++] = (char)('0' + (v % 10));
        v /= 10;
    }
    while (k > 0 && *n + 1 < cap) buf[(*n)++] = tmp[--k];
}

/* One-shot [boot-timing] milestone when mainScreen actually slept > 0 ms.
 * Strictly gated on IOSWINE_BOOT_TIMING=1 so default logs stay clean. */
static void ms_boot_mark_wait(uint32_t waited_ms) {
    const char *en;
    char line[192];
    size_t n = 0;
    uint64_t now;
    if (waited_ms == 0) return;
    en = ms_getenv("IOSWINE_BOOT_TIMING");
    if (!en || en[0] != '1' || en[1] != '\0') return;
    if (__atomic_exchange_n(&ms_boot_wait_logged, 1, __ATOMIC_ACQ_REL)) return;
    now = ms_now_ns();
    ms_buf_add(line, &n, sizeof(line), "[boot-timing] clock=CLOCK_MONOTONIC tid=");
    ms_buf_u64(line, &n, sizeof(line), ms_tid());
    ms_buf_add(line, &n, sizeof(line), " event=mainscreen_wait mono_ms=");
    ms_buf_u64(line, &n, sizeof(line), now / 1000000ULL);
    ms_buf_add(line, &n, sizeof(line), " now_ns=");
    ms_buf_u64(line, &n, sizeof(line), now);
    ms_buf_add(line, &n, sizeof(line), " wait_ms=");
    ms_buf_u64(line, &n, sizeof(line), (uint64_t)waited_ms);
    if (n + 1 < sizeof(line)) line[n++] = '\n';
    line[n] = '\0';
    ms_log(line);
}

/* Responsive poll backoff: 2 ms -> 3 ms -> 5 ms -> 10 ms (sums to 20 ms
 * on the 4th poll, then 10 ms steady-state), clamped to remaining budget. */
static uint32_t ms_poll_step_ms(uint32_t waited, uint32_t budget) {
    uint32_t rem = budget - waited;
    uint32_t step;
    if (waited < 2u) step = 2u;
    else if (waited < 5u) step = 3u;
    else if (waited < 10u) step = 5u;
    else step = MS_POLL_MS;
    return step < rem ? step : rem;
}

/* Parse IOSWINE_MAINSCREEN_WAIT_MS (decimal ms, clamped to
 * 0..30000); default MS_WAIT_SCENE_MS when unset or invalid. */
static uint32_t ms_wait_budget_ms(void) {
    const char *s = ms_getenv("IOSWINE_MAINSCREEN_WAIT_MS");
    uint32_t v = 0;
    uint32_t digits = 0;
    if (!s) return MS_WAIT_SCENE_MS;
    while (*s >= '0' && *s <= '9' && digits < 5) {
        v = v * 10u + (uint32_t)(*s - '0');
        s++;
        digits++;
    }
    if (digits == 0 || *s != '\0') return MS_WAIT_SCENE_MS;
    if (v > 30000u) v = 30000u;
    return v;
}

/* ------------------------------------------------------------------ */
/* Scene state (fakeboard on device, ops table on host)                */
/* ------------------------------------------------------------------ */

static int ms_scene_state(void) {
#ifdef MAINSCREEN_HOST_TEST
    if (ms_ops && ms_ops->scene_state_fn) return ms_ops->scene_state_fn();
    return MS_SCENE_NONE;
#elif defined(__aarch64__)
    return fakeboard_scene_state();
#else
    return MS_SCENE_NONE;
#endif
}

/* 1 when a scene can still arrive (fakeboard inited), else 0. */
static int ms_scene_expected(void) {
#ifdef MAINSCREEN_HOST_TEST
    if (ms_ops && ms_ops->scene_expected_fn) return ms_ops->scene_expected_fn();
    return 0;
#elif defined(__aarch64__)
    return fakeboard_is_inited();
#else
    return 0;
#endif
}

/* ------------------------------------------------------------------ */
/* The hook                                                            */
/* ------------------------------------------------------------------ */

/* Call the saved original +[UIScreen mainScreen] IMP. Same direct
 * cast-and-call pattern keyboard.c uses for its saved IMPs. */
typedef void *(*ms_id_msg_t)(void *self, void *cmd);

static void *ms_call_orig(void *cls, void *sel) {
    ms_id_msg_t orig = (ms_id_msg_t)ms_orig_mainScreen;
    if (!orig) return NULL;
    return orig(cls, sel);
}

/* Number of objects in +[UIScreen screens], or 0 when the class,
 * the selectors, or the call itself are unavailable. */
static uint64_t ms_screens_count(void) {
    void *arr;
    if (!ms_objc_msgSend || !ms_uiscreen_class || !ms_sel_screens || !ms_sel_count) return 0;
    arr = ((ms_id_msg_t)ms_objc_msgSend)(ms_uiscreen_class, ms_sel_screens);
    if (!arr) return 0;
    return ((uint64_t (*)(void *, void *))ms_objc_msgSend)(arr, ms_sel_count);
}

/* Replacement for +[UIScreen mainScreen]. No re-entrancy guard is
 * needed: the hook calls only fakeboard state, nanosleep, and
 * +[UIScreen screens] / -[NSArray count], none of which calls
 * mainScreen (mainScreen is the caller of screens, not the other
 * way round), and the original mainScreen reads screens directly
 * without calling mainScreen again. */
static void *ms_hook_mainScreen(void *cls, void *sel) {
    uint32_t waited_scene = 0;
    uint32_t waited_screens = 0;
    uint32_t budget;
    if (!ms_scene_expected() || ms_screens_count() != 0) return ms_call_orig(cls, sel);
    /* A main-queue caller cannot service a pending handshake while it
     * sleeps. Recheck the actual UIKit screen list on every poll. */
    budget = ms_wait_budget_ms();
    while (ms_scene_state() == MS_SCENE_NONE && waited_scene < budget) {
        uint32_t step = ms_poll_step_ms(waited_scene, budget);
        ms_sleep_ms(step);
        waited_scene += step;
        if (ms_screens_count() != 0) {
            ms_log("[mainscreen] screen ready during scene wait\n");
            ms_boot_mark_wait(waited_scene);
            return ms_call_orig(cls, sel);
        }
    }
    if (ms_scene_state() == MS_SCENE_NONE) {
        /* Timed out: preserve UIKit's behavior if the list is still empty. */
        ms_log("[mainscreen] mainScreen waited for scene, none arrived\n");
        if (waited_scene > 0) ms_boot_mark_wait(waited_scene);
        return ms_call_orig(cls, sel);
    }
    if (waited_scene > 0) ms_log("[mainscreen] mainScreen waited for scene\n");
    /* Phase 2: wait briefly for screens to become non-empty. The
     * scene-create callout may still be queued when the state
     * flips; this covers the gap between "scene queued" and
     * "UIScreen registered in screens". */
    while (ms_screens_count() == 0 && waited_screens < MS_WAIT_SCREENS_MS) {
        uint32_t step = ms_poll_step_ms(waited_screens, MS_WAIT_SCREENS_MS);
        ms_sleep_ms(step);
        waited_screens += step;
    }
    if (waited_screens == MS_WAIT_SCREENS_MS) ms_log("[mainscreen] screens wait reached 500 ms\n");
    else if (waited_screens) ms_log("[mainscreen] mainScreen waited for screens\n");
    if (waited_scene + waited_screens > 0) ms_boot_mark_wait(waited_scene + waited_screens);
    return ms_call_orig(cls, sel);
}

/* ------------------------------------------------------------------ */
/* Install                                                             */
/* ------------------------------------------------------------------ */

static int ms_ensure_syms(void) {
    if (ms_syms_resolved) return 0;
    ms_objc_getClass = (void *(*)(const char *))ms_sign_fn(ms_dlsym("objc_getClass"));
    ms_sel_registerName = (void *(*)(const char *))ms_sign_fn(ms_dlsym("sel_registerName"));
    ms_class_getClassMethod = (void *(*)(void *, void *))ms_sign_fn(ms_dlsym("class_getClassMethod"));
    ms_method_setImplementation = (void *(*)(void *, void *))ms_sign_fn(ms_dlsym("method_setImplementation"));
    ms_objc_msgSend = ms_sign_fn(ms_dlsym("objc_msgSend"));
    if (!ms_objc_getClass || !ms_sel_registerName || !ms_class_getClassMethod ||
        !ms_method_setImplementation || !ms_objc_msgSend) {
        return -1;
    }
    ms_syms_resolved = 1;
    return 0;
}

int mainscreen_install_hooks(void) {
    const char *off;
    void *cls;
    void *m;
    if (ms_hooks_installed) return 0;
    off = ms_getenv("IOSWINE_NO_MAINSCREEN");
    if (off && off[0] == '1' && off[1] == '\0') {
        ms_log("[mainscreen] hooks disabled by IOSWINE_NO_MAINSCREEN=1\n");
        return -1;
    }
    if (ms_ensure_syms() != 0) {
        ms_log("[mainscreen] hooks unavailable (missing runtime symbols)\n");
        return -1;
    }
    cls = ms_objc_getClass("UIScreen");
    if (!cls) {
        ms_log("[mainscreen] UIScreen class not found, hooks off\n");
        return -1;
    }
    ms_uiscreen_class = cls;
    ms_sel_mainScreen = ms_sel_registerName("mainScreen");
    ms_sel_screens = ms_sel_registerName("screens");
    ms_sel_count = ms_sel_registerName("count");
    if (!ms_sel_mainScreen || !ms_sel_screens || !ms_sel_count) {
        ms_log("[mainscreen] selectors missing, hooks off\n");
        return -1;
    }
    m = ms_class_getClassMethod(cls, ms_sel_mainScreen);
    if (!m) {
        ms_log("[mainscreen] +[UIScreen mainScreen] method missing, hooks off\n");
        return -1;
    }
    ms_orig_mainScreen = ms_method_setImplementation(m, ms_sign_fn((void *)ms_hook_mainScreen));
    if (!ms_orig_mainScreen) {
        ms_log("[mainscreen] method_setImplementation failed, hooks off\n");
        return -1;
    }
    ms_hooks_installed = 1;
    ms_log("[mainscreen] +[UIScreen mainScreen] hook installed\n");
    return 0;
}

int mainscreen_hooks_installed(void) {
    return ms_hooks_installed;
}

#ifdef MAINSCREEN_HOST_TEST
void mainscreen_test_configure(const ms_ops_t *ops) {
    ms_ops = ops;
    ms_objc_getClass = NULL;
    ms_sel_registerName = NULL;
    ms_class_getClassMethod = NULL;
    ms_method_setImplementation = NULL;
    ms_objc_msgSend = NULL;
    ms_orig_mainScreen = NULL;
    ms_uiscreen_class = NULL;
    ms_sel_mainScreen = NULL;
    ms_sel_screens = NULL;
    ms_sel_count = NULL;
    ms_hooks_installed = 0;
    ms_syms_resolved = 0;
    ms_boot_wait_logged = 0;
}

void mainscreen_test_reset(void) {
    mainscreen_test_configure(ms_ops);
}

void *mainscreen_test_imp(void) {
    if (!ms_hooks_installed) return NULL;
    return ms_sign_fn((void *)ms_hook_mainScreen);
}

void *mainscreen_test_orig(void) {
    if (!ms_hooks_installed) return NULL;
    return ms_orig_mainScreen;
}
#endif /* MAINSCREEN_HOST_TEST */
