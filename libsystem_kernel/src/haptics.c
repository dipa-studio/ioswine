/*
 * haptics.c - Guest-side iOS haptics observer and presenter bridge.
 *
 * Roadmap Stage 5 #30. Freestanding C11 for libsystem_kernel.dylib
 * (arm64e, no libc beyond <stdint.h>/<stddef.h>, no malloc, no
 * __thread, no static function-pointer tables).
 *
 * Mirrors keyboard.c and mainscreen.c: resolves ObjC runtime symbols
 * via dyld4::gAPIs (0x1ec954040 on 23G90) with arm64e PAC signing,
 * swizzles the public UIKit feedback generator entry points via
 * class_getInstanceMethod + method_setImplementation, and translates
 * feedback calls into a versioned 32-byte wire packet (LE ASCII "HPTC")
 * with intensity clamping, thread-safe rate limiting, per-thread
 * re-entrancy guards, host capability negotiation, and explicit
 * missing-transport / unsupported-effect handling.
 *
 * The pinned 23G90 layout and MobileGestalt gates are described below.
 *
 * No em dashes are used in this file.
 */
#include "haptics.h"

#if !defined(HAPTICS_HOST_TEST) && defined(__aarch64__)
#include "linux.h"
extern const char *lsk_getenv(const char *name);
#endif

/* Active-presenter transport hooks from present.c (076).
 * Strong symbols in libsystem_kernel.dylib (__APPLE__); weak on Linux ELF
 * host tests so standalone haptics_test links without present.c while
 * end-to-end host tests link against the real present.c. */
#if defined(__APPLE__)
extern int present_connected(void);
extern int present_peer_supports_haptics(void);
extern uint32_t present_peer_haptic_caps(void);
extern int present_send_haptic(const uint8_t *payload, size_t len);
#else
__attribute__((weak)) extern int present_connected(void);
__attribute__((weak)) extern int present_peer_supports_haptics(void);
__attribute__((weak)) extern uint32_t present_peer_haptic_caps(void);
__attribute__((weak)) extern int present_send_haptic(const uint8_t *payload, size_t len);
#endif

/* ------------------------------------------------------------------ */
/* Pinned 23G90 constants                                              */
/* ------------------------------------------------------------------ */

/* dyld4::gAPIs in libdyld (__TPRO_CONST), pinned 23G90 cache.
 * Same addresses used by keyboard.c, mainscreen.c, cadisplay.c. */
#define HP_GAPIS_ADDR                  0x1ec954040ULL
#define HP_GAPIS_OBJ_DISC              0x63faULL
#define HP_SLOT_DLSYM                  16ULL
#define HP_DIV_DLSYM                   0x839dULL

/* Pinned 23G90 dyld shared cache base and UUID offset (header+0x58). */
#define HP_DSC_BASE_ADDR               0x180000000ULL
#define HP_DSC_UUID_ADDR               (HP_DSC_BASE_ADDR + 0x58ULL)

/* Verified 23G90 offset of UIImpactFeedbackGenerator._style
 * (UIKitCore 0x1e9da2000 + 548 = 0xa8). Used ONLY as fallback when
 * class_getInstanceVariable/ivar_getOffset are unavailable AND the
 * mapped DSC UUID matches pinned 23G90. */
#define HP_IMPACT_STYLE_OFFSET_23G90   ((intptr_t)0xa8)

/* Mirrors ISWS_READY_FLAG_HAPTICS / ISWS_READY_HAPTIC_CAPS_MASK from
 * android/surface/src/common/protocol.h. */
#define HP_READY_FLAG_HAPTICS          0x00000001u
#define HP_READY_HAPTIC_CAPS_MASK      0x00003ffeu

/* 1 second in nanoseconds for the sliding burst window. */
#define HP_ONE_SECOND_NS               1000000000ULL

/* IEEE-754 binary32 representation of +1.0f. Any canonical float in
 * [+0.0f, 1.0f] has bit pattern u <= 0x3f800000u (rejecting negatives,
 * -0.0f, > 1.0f, +/-Inf, and all NaNs). */
#define HP_F32_ONE_BITS                0x3f800000u

/* Per-thread re-entrancy tracking slots (avoids __thread, thread-safe). */
#define HP_RECURSION_SLOTS             32u

/* ------------------------------------------------------------------ */
/* Runtime state (all zero-initialized in .bss, no static fn tables)   */
/* ------------------------------------------------------------------ */

#ifdef HAPTICS_HOST_TEST
static const haptics_test_ops_t *g_test_ops;
#endif

static volatile int g_lock;

static int g_defaults_inited;
static int g_env_checked;
static int g_env_disabled;
static int g_enabled;
static int g_observe_only;
static int g_host_enabled;
static int g_trace;
static uint32_t g_host_caps;

static uint64_t g_min_interval_ns;
static uint64_t g_selection_interval_ns;
static uint32_t g_max_per_sec;

static int g_has_last_ts;
static int64_t g_last_ts_ns;
static int g_has_last_sel_ts;
static int64_t g_last_sel_ts_ns;

static int64_t g_burst_ts[HAPTICS_BURST_RING_CAP];
static uint32_t g_burst_head;
static uint32_t g_burst_count;

static uint32_t g_seq;
static haptics_stats_t g_stats;

static haptics_sink_fn g_sink;
static void *g_sink_ctx;

/* Resolved ObjC runtime functions (individual statics, no tables). */
enum { HP_HOOKS_IDLE = 0, HP_HOOKS_INSTALLING = 1, HP_HOOKS_INSTALLED = 2 };
static int g_syms_resolved;
static int g_hooks_state;
static void *(*hp_objc_getClass)(const char *name);
static void *(*hp_sel_registerName)(const char *name);
static void *(*hp_class_getInstanceMethod)(void *cls, void *sel);
static void *(*hp_method_getImplementation)(void *method);
static void *(*hp_method_setImplementation)(void *method, void *imp);
static void *(*hp_class_getInstanceVariable)(void *cls, const char *name);
static intptr_t (*hp_ivar_getOffset)(void *ivar);

static intptr_t g_impact_style_offset;

/* Saved original IMPs for swizzled UIKit generator methods. */
static void *g_orig_impact;
static void *g_orig_impact_intensity;
static void *g_orig_impact_location;
static void *g_orig_impact_intensity_location;
static void *g_orig_selection;
static void *g_orig_selection_location;
static void *g_orig_notification;
static void *g_orig_notification_location;

/* Per-thread re-entrancy table (keyed by OS/test thread ID). Guards
 * against nested selector chains on the same thread (such as 23G90
 * selectionChanged -> selectionChangedAtLocation:) without blocking
 * unrelated concurrent calls on other threads. */
typedef struct {
    uint64_t tid;
    uint32_t depth;
} hp_reent_slot_t;

static hp_reent_slot_t g_reent_slots[HP_RECURSION_SLOTS];

/* ------------------------------------------------------------------ */
/* Freestanding spinlock, thread ID, and cache UUID verification       */
/* ------------------------------------------------------------------ */

static void hp_lock_acquire(void) {
    uint32_t spins = 0;
    while (__atomic_exchange_n(&g_lock, 1, __ATOMIC_ACQUIRE) != 0) {
        while (__atomic_load_n(&g_lock, __ATOMIC_RELAXED) != 0) {
            spins++;
#if !defined(HAPTICS_HOST_TEST) && defined(__aarch64__)
            if ((spins & 0x3fu) == 0u) (void)sys0(SYS_sched_yield);
#else
            (void)spins;
#endif
        }
    }
}

static void hp_lock_release(void) {
    __atomic_store_n(&g_lock, 0, __ATOMIC_RELEASE);
}

static uint64_t hp_current_tid(void) {
#ifdef HAPTICS_HOST_TEST
    if (g_test_ops && g_test_ops->tid_fn) {
        uint64_t t = g_test_ops->tid_fn();
        return t ? t : 1ULL;
    }
    return 1ULL;
#elif defined(__aarch64__)
    long t = sys0(SYS_gettid);
    return (t > 0) ? (uint64_t)t : 1ULL;
#else
    return 1ULL;
#endif
}

/* Enter a UIKit hook on thread tid. Returns 1 if this is the outermost
 * entry on this thread (caller should emit), 0 if nested or slots full. */
static int hp_reent_enter(uint64_t tid) {
    uint32_t i;
    uint32_t free_idx = HP_RECURSION_SLOTS;
    int outermost = 0;
    hp_lock_acquire();
    for (i = 0; i < HP_RECURSION_SLOTS; i++) {
        if (g_reent_slots[i].tid == tid && g_reent_slots[i].depth > 0u) {
            g_reent_slots[i].depth++;
            hp_lock_release();
            return 0;
        }
        if (free_idx == HP_RECURSION_SLOTS && g_reent_slots[i].depth == 0u) {
            free_idx = i;
        }
    }
    if (free_idx < HP_RECURSION_SLOTS) {
        g_reent_slots[free_idx].tid = tid;
        g_reent_slots[free_idx].depth = 1u;
        outermost = 1;
    }
    hp_lock_release();
    return outermost;
}

static void hp_reent_leave(uint64_t tid) {
    uint32_t i;
    hp_lock_acquire();
    for (i = 0; i < HP_RECURSION_SLOTS; i++) {
        if (g_reent_slots[i].tid == tid && g_reent_slots[i].depth > 0u) {
            g_reent_slots[i].depth--;
            if (g_reent_slots[i].depth == 0u) {
                g_reent_slots[i].tid = 0ULL;
            }
            break;
        }
    }
    hp_lock_release();
}

static int hp_cache_uuid_matches_23g90(void) {
#ifdef HAPTICS_HOST_TEST
    if (g_test_ops && g_test_ops->dsc_uuid_matches_23g90_fn) {
        return g_test_ops->dsc_uuid_matches_23g90_fn() ? 1 : 0;
    }
    return 0;
#elif defined(__aarch64__)
    static const uint8_t pinned_uuid[16] = {
        0xf2, 0x16, 0xd3, 0xf4, 0x70, 0x64, 0x33, 0x59,
        0x88, 0x40, 0x41, 0xc1, 0xd1, 0xa2, 0xa7, 0x2e
    };
    unsigned char vec[4];
    long r;
    const uint8_t *p;
    size_t i;
    /* Probe mapping via mincore (4K or 16K page size) before dereferencing. */
    r = sys3(SYS_mincore, (long)HP_DSC_BASE_ADDR, 4096L, (long)vec);
    if (r == -22 /* EINVAL on 16K kernel */) {
        r = sys3(SYS_mincore, (long)HP_DSC_BASE_ADDR, 16384L, (long)vec);
    }
    if (r != 0) return 0;
    p = (const uint8_t *)HP_DSC_UUID_ADDR;
    for (i = 0; i < 16u; i++) {
        if (p[i] != pinned_uuid[i]) return 0;
    }
    return 1;
#else
    return 0;
#endif
}

/* ------------------------------------------------------------------ */
/* Freestanding helpers                                                */
/* ------------------------------------------------------------------ */

/* Caller must hold g_lock. */
static void hp_ensure_defaults_locked(void) {
    if (g_defaults_inited) return;
    g_defaults_inited = 1;
    g_enabled = 1;
    g_observe_only = 0;
    g_host_enabled = 1;
    g_trace = 0;
    g_host_caps = HAPTICS_CAP_ALL;
    g_min_interval_ns = HAPTICS_DEFAULT_MIN_INTERVAL_NS;
    g_selection_interval_ns = HAPTICS_DEFAULT_SELECTION_INTERVAL_NS;
    g_max_per_sec = HAPTICS_DEFAULT_MAX_PER_SEC;
    g_impact_style_offset = -1;
}

static size_t hp_strlen(const char *s) {
    size_t n = 0;
    if (s) {
        while (s[n] != '\0') n++;
    }
    return n;
}

static int hp_streq1(const char *s, char c) {
    return (s != NULL && s[0] == c && s[1] == '\0') ? 1 : 0;
}

static const char *hp_getenv(const char *name) {
    if (!name) return NULL;
#ifdef HAPTICS_HOST_TEST
    if (g_test_ops && g_test_ops->getenv_fn) {
        return g_test_ops->getenv_fn(name);
    }
    return NULL;
#elif defined(__aarch64__)
    return lsk_getenv(name);
#else
    return NULL;
#endif
}

static void hp_log_write(const char *buf, size_t len) {
    if (!buf || len == 0) return;
#ifdef HAPTICS_HOST_TEST
    if (g_test_ops && g_test_ops->log_fn) {
        g_test_ops->log_fn(buf, len);
    }
#elif defined(__aarch64__)
    sys_write(2, buf, len);
#else
    (void)buf;
    (void)len;
#endif
}

static void hp_log_str(const char *s) {
    hp_log_write(s, hp_strlen(s));
}

static size_t hp_buf_append_str(char *dst, size_t pos, size_t cap, const char *s) {
    if (!s) return pos;
    while (*s && pos + 1u < cap) {
        dst[pos++] = *s++;
    }
    return pos;
}

static size_t hp_buf_append_u32(char *dst, size_t pos, size_t cap, uint32_t v) {
    char tmp[12];
    size_t n = 0;
    do {
        tmp[n++] = (char)('0' + (v % 10u));
        v /= 10u;
    } while (v != 0u && n < sizeof(tmp));
    while (n > 0u && pos + 1u < cap) {
        dst[pos++] = tmp[--n];
    }
    return pos;
}

static void hp_trace_event(int trace, const char *tag, haptics_effect_t req,
                           haptics_effect_t eff, float intensity,
                           uint16_t flags) {
    char line[160];
    size_t n = 0;
    uint32_t pct;
    if (!trace) return;
    pct = (uint32_t)(intensity * 100.0f + 0.5f);
    if (pct > 100u) pct = 100u;
    n = hp_buf_append_str(line, n, sizeof(line), "[haptics] ");
    n = hp_buf_append_str(line, n, sizeof(line), tag);
    n = hp_buf_append_str(line, n, sizeof(line), " req=");
    n = hp_buf_append_str(line, n, sizeof(line), haptics_effect_name(req));
    n = hp_buf_append_str(line, n, sizeof(line), " eff=");
    n = hp_buf_append_str(line, n, sizeof(line), haptics_effect_name(eff));
    n = hp_buf_append_str(line, n, sizeof(line), " pct=");
    n = hp_buf_append_u32(line, n, sizeof(line), pct);
    if (flags & HAPTICS_FLAG_FALLBACK) {
        n = hp_buf_append_str(line, n, sizeof(line), " fallback=1");
    }
    n = hp_buf_append_str(line, n, sizeof(line), "\n");
    hp_log_write(line, n);
}

static int64_t hp_now_ns(void) {
#ifdef HAPTICS_HOST_TEST
    if (g_test_ops && g_test_ops->now_ns_fn) {
        return g_test_ops->now_ns_fn();
    }
    return 0;
#elif defined(__aarch64__)
    struct {
        int64_t tv_sec;
        int64_t tv_nsec;
    } ts;
    ts.tv_sec = 0;
    ts.tv_nsec = 0;
    if (sys2(SYS_clock_gettime, 1 /* CLOCK_MONOTONIC */, (long)&ts) != 0) {
        return 0;
    }
    if (ts.tv_sec < 0 || ts.tv_nsec < 0) return 0;
    return ts.tv_sec * 1000000000LL + ts.tv_nsec;
#else
    return 0;
#endif
}

static int hp_presenter_connected(void) {
#if defined(__APPLE__)
    return present_connected();
#else
    return present_connected ? present_connected() : 0;
#endif
}

static int hp_presenter_supports_haptics(void) {
#if defined(__APPLE__)
    return present_peer_supports_haptics();
#else
    return present_peer_supports_haptics ? present_peer_supports_haptics() : 0;
#endif
}

static int hp_presenter_send_haptic(const uint8_t *wire, size_t len) {
#if defined(__APPLE__)
    return present_send_haptic(wire, len);
#else
    return present_send_haptic ? present_send_haptic(wire, len) : -1;
#endif
}

/* Little-endian wire primitives (unaligned-safe, no libc memcpy). */

static void hp_wr_u16le(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
}

static void hp_wr_u32le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static void hp_wr_u64le(uint8_t *p, uint64_t v) {
    int i;
    for (i = 0; i < 8; i++) {
        p[i] = (uint8_t)((v >> (8 * i)) & 0xffu);
    }
}

static uint16_t hp_rd_u16le(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t hp_rd_u32le(const uint8_t *p) {
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint64_t hp_rd_u64le(const uint8_t *p) {
    uint64_t v = 0;
    int i;
    for (i = 7; i >= 0; i--) {
        v = (v << 8) | (uint64_t)p[i];
    }
    return v;
}

static uint32_t hp_f32_to_bits(float f) {
    union {
        float f;
        uint32_t u;
    } cvt;
    cvt.f = f;
    return cvt.u;
}

static float hp_bits_to_f32(uint32_t u) {
    union {
        float f;
        uint32_t u;
    } cvt;
    cvt.u = u;
    return cvt.f;
}

static uint64_t hp_i64_to_u64(int64_t v) {
    union {
        int64_t i;
        uint64_t u;
    } cvt;
    cvt.i = v;
    return cvt.u;
}

static int64_t hp_u64_to_i64(uint64_t u) {
    union {
        int64_t i;
        uint64_t u;
    } cvt;
    cvt.u = u;
    return cvt.i;
}

static void hp_copy_event(haptics_event_t *dst, const haptics_event_t *src) {
    dst->magic = src->magic;
    dst->version = src->version;
    dst->flags = src->flags;
    dst->effect = src->effect;
    dst->requested_effect = src->requested_effect;
    dst->source = src->source;
    dst->reserved = src->reserved;
    dst->intensity = src->intensity;
    dst->duration_ms = src->duration_ms;
    dst->seq = src->seq;
    dst->timestamp_ns = src->timestamp_ns;
}

/* ------------------------------------------------------------------ */
/* DSC dlsym + arm64e PAC signing (mirrors keyboard.c / mainscreen.c)  */
/* ------------------------------------------------------------------ */

static void *hp_sign_fn(void *p) {
    if (!p) return NULL;
#if defined(__aarch64__) && !defined(HAPTICS_HOST_TEST)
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

#if defined(__aarch64__) && !defined(HAPTICS_HOST_TEST)
static __attribute__((noinline)) void *hp_gapis_call2(uint64_t slot, uint64_t div,
                                                      uint64_t arg1, uint64_t arg2) {
    uint64_t obj = *(volatile uint64_t *)HP_GAPIS_ADDR;
    uint64_t vt;
    uint64_t obj_div;
    uint64_t slot_addr;
    uint64_t fn;
    uint64_t fn_div;
    if (!obj) return NULL;
    vt = *(volatile uint64_t *)obj;
    obj_div = (obj & 0x0000ffffffffffffULL) | (HP_GAPIS_OBJ_DISC << 48);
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

static void *hp_dlsym(const char *name) {
    if (!name) return NULL;
#ifdef HAPTICS_HOST_TEST
    if (g_test_ops && g_test_ops->dlsym_fn) {
        return g_test_ops->dlsym_fn(name);
    }
    return NULL;
#elif defined(__aarch64__)
    return hp_gapis_call2(HP_SLOT_DLSYM, HP_DIV_DLSYM,
                          (uint64_t)(intptr_t)-2 /* RTLD_DEFAULT */,
                          (uint64_t)name);
#else
    return NULL;
#endif
}

/* ------------------------------------------------------------------ */
/* Translation, clamping, and capability fallback                      */
/* ------------------------------------------------------------------ */

static int hp_effect_valid(uint32_t eff) {
    return (eff >= 1u && eff <= HAPTICS_EFFECT_MAX) ? 1 : 0;
}

static int hp_source_valid(uint32_t src) {
    return (src >= 1u && src <= HAPTICS_SOURCE_MAX) ? 1 : 0;
}

float haptics_clamp_intensity(double intensity) {
    /* NaN, -Inf, negative values, and -0.0 all fail (intensity > 0.0)
     * and normalize to canonical +0.0f, matching 23G90 UIImpactFeedbackGenerator. */
    if (!(intensity > 0.0)) return 0.0f;
    if (intensity >= 1.0) return 1.0f;
    {
        float f = (float)intensity;
        if (!(f > 0.0f)) return 0.0f;
        if (f >= 1.0f) return 1.0f;
        return f;
    }
}

haptics_effect_t haptics_from_ui_impact_style(int64_t ui_style) {
    switch (ui_style) {
    case HAPTICS_UI_IMPACT_LIGHT:  return HAPTICS_EFFECT_IMPACT_LIGHT;
    case HAPTICS_UI_IMPACT_MEDIUM: return HAPTICS_EFFECT_IMPACT_MEDIUM;
    case HAPTICS_UI_IMPACT_HEAVY:  return HAPTICS_EFFECT_IMPACT_HEAVY;
    case HAPTICS_UI_IMPACT_SOFT:   return HAPTICS_EFFECT_IMPACT_SOFT;
    case HAPTICS_UI_IMPACT_RIGID:  return HAPTICS_EFFECT_IMPACT_RIGID;
    default:                       return HAPTICS_EFFECT_NONE;
    }
}

haptics_effect_t haptics_from_ui_notification_type(int64_t ui_type) {
    switch (ui_type) {
    case HAPTICS_UI_NOTIFY_SUCCESS: return HAPTICS_EFFECT_NOTIFY_SUCCESS;
    case HAPTICS_UI_NOTIFY_WARNING: return HAPTICS_EFFECT_NOTIFY_WARNING;
    case HAPTICS_UI_NOTIFY_ERROR:   return HAPTICS_EFFECT_NOTIFY_ERROR;
    default:                        return HAPTICS_EFFECT_NONE;
    }
}

haptics_effect_t haptics_from_system_sound_id(uint32_t sound_id) {
    switch (sound_id) {
    case HAPTICS_SSID_PEEK:    return HAPTICS_EFFECT_LEGACY_PEEK;
    case HAPTICS_SSID_POP:     return HAPTICS_EFFECT_LEGACY_POP;
    case HAPTICS_SSID_NOPE:    return HAPTICS_EFFECT_LEGACY_NOPE;
    case HAPTICS_SSID_VIBRATE: return HAPTICS_EFFECT_LEGACY_VIBRATE;
    default:                   return HAPTICS_EFFECT_NONE;
    }
}

uint32_t haptics_default_duration_ms(haptics_effect_t effect) {
    switch (effect) {
    case HAPTICS_EFFECT_IMPACT_LIGHT:   return 10u;
    case HAPTICS_EFFECT_IMPACT_MEDIUM:  return 18u;
    case HAPTICS_EFFECT_IMPACT_HEAVY:   return 30u;
    case HAPTICS_EFFECT_IMPACT_SOFT:    return 14u;
    case HAPTICS_EFFECT_IMPACT_RIGID:   return 12u;
    case HAPTICS_EFFECT_SELECTION:      return 6u;
    case HAPTICS_EFFECT_NOTIFY_SUCCESS: return 20u;
    case HAPTICS_EFFECT_NOTIFY_WARNING: return 30u;
    case HAPTICS_EFFECT_NOTIFY_ERROR:   return 40u;
    case HAPTICS_EFFECT_LEGACY_PEEK:    return 10u;
    case HAPTICS_EFFECT_LEGACY_POP:     return 18u;
    case HAPTICS_EFFECT_LEGACY_NOPE:    return 40u;
    case HAPTICS_EFFECT_LEGACY_VIBRATE: return 400u;
    default:                            return 0u;
    }
}

const char *haptics_effect_name(haptics_effect_t effect) {
    switch (effect) {
    case HAPTICS_EFFECT_IMPACT_LIGHT:   return "impact_light";
    case HAPTICS_EFFECT_IMPACT_MEDIUM:  return "impact_medium";
    case HAPTICS_EFFECT_IMPACT_HEAVY:   return "impact_heavy";
    case HAPTICS_EFFECT_IMPACT_SOFT:    return "impact_soft";
    case HAPTICS_EFFECT_IMPACT_RIGID:   return "impact_rigid";
    case HAPTICS_EFFECT_SELECTION:      return "selection";
    case HAPTICS_EFFECT_NOTIFY_SUCCESS: return "notify_success";
    case HAPTICS_EFFECT_NOTIFY_WARNING: return "notify_warning";
    case HAPTICS_EFFECT_NOTIFY_ERROR:   return "notify_error";
    case HAPTICS_EFFECT_LEGACY_PEEK:    return "legacy_peek";
    case HAPTICS_EFFECT_LEGACY_POP:     return "legacy_pop";
    case HAPTICS_EFFECT_LEGACY_NOPE:    return "legacy_nope";
    case HAPTICS_EFFECT_LEGACY_VIBRATE: return "legacy_vibrate";
    default:                            return "none";
    }
}

static haptics_effect_t hp_pick_fallback(uint32_t host_caps,
                                         const uint8_t *chain,
                                         size_t count) {
    size_t i;
    for (i = 0; i < count; i++) {
        uint8_t cand = chain[i];
        if (cand != 0u && (host_caps & HAPTICS_CAP_BIT(cand)) != 0u) {
            return (haptics_effect_t)cand;
        }
    }
    return HAPTICS_EFFECT_NONE;
}

haptics_status_t haptics_resolve_effect(haptics_effect_t requested,
                                        uint32_t host_caps,
                                        haptics_effect_t *resolved_out,
                                        int *used_fallback_out) {
    haptics_effect_t chosen = HAPTICS_EFFECT_NONE;
    if (resolved_out) *resolved_out = HAPTICS_EFFECT_NONE;
    if (used_fallback_out) *used_fallback_out = 0;

    if (!hp_effect_valid((uint32_t)requested)) {
        return HAPTICS_STATUS_INVALID;
    }

    if ((host_caps & HAPTICS_CAP_BIT(requested)) != 0u) {
        if (resolved_out) *resolved_out = requested;
        if (used_fallback_out) *used_fallback_out = 0;
        return HAPTICS_STATUS_OK;
    }

    /* Deterministic per-effect fallback chains when the Android device
     * lacks a specific primitive or predefined waveform. Subtle ticks
     * (selection, peek) never degrade into a 400 ms vibrate. */
    switch (requested) {
    case HAPTICS_EFFECT_IMPACT_SOFT: {
        static const uint8_t chain[] = {
            HAPTICS_EFFECT_IMPACT_LIGHT, HAPTICS_EFFECT_IMPACT_MEDIUM,
            HAPTICS_EFFECT_SELECTION, HAPTICS_EFFECT_LEGACY_VIBRATE
        };
        chosen = hp_pick_fallback(host_caps, chain, sizeof(chain));
        break;
    }
    case HAPTICS_EFFECT_IMPACT_RIGID: {
        static const uint8_t chain[] = {
            HAPTICS_EFFECT_IMPACT_HEAVY, HAPTICS_EFFECT_IMPACT_MEDIUM,
            HAPTICS_EFFECT_IMPACT_LIGHT, HAPTICS_EFFECT_LEGACY_VIBRATE
        };
        chosen = hp_pick_fallback(host_caps, chain, sizeof(chain));
        break;
    }
    case HAPTICS_EFFECT_IMPACT_LIGHT: {
        static const uint8_t chain[] = {
            HAPTICS_EFFECT_SELECTION, HAPTICS_EFFECT_IMPACT_MEDIUM,
            HAPTICS_EFFECT_LEGACY_VIBRATE
        };
        chosen = hp_pick_fallback(host_caps, chain, sizeof(chain));
        break;
    }
    case HAPTICS_EFFECT_IMPACT_MEDIUM: {
        static const uint8_t chain[] = {
            HAPTICS_EFFECT_IMPACT_LIGHT, HAPTICS_EFFECT_IMPACT_HEAVY,
            HAPTICS_EFFECT_LEGACY_VIBRATE
        };
        chosen = hp_pick_fallback(host_caps, chain, sizeof(chain));
        break;
    }
    case HAPTICS_EFFECT_IMPACT_HEAVY: {
        static const uint8_t chain[] = {
            HAPTICS_EFFECT_IMPACT_MEDIUM, HAPTICS_EFFECT_LEGACY_VIBRATE
        };
        chosen = hp_pick_fallback(host_caps, chain, sizeof(chain));
        break;
    }
    case HAPTICS_EFFECT_SELECTION: {
        static const uint8_t chain[] = {
            HAPTICS_EFFECT_IMPACT_LIGHT, HAPTICS_EFFECT_IMPACT_MEDIUM
        };
        chosen = hp_pick_fallback(host_caps, chain, sizeof(chain));
        break;
    }
    case HAPTICS_EFFECT_NOTIFY_SUCCESS: {
        static const uint8_t chain[] = {
            HAPTICS_EFFECT_IMPACT_MEDIUM, HAPTICS_EFFECT_IMPACT_LIGHT,
            HAPTICS_EFFECT_LEGACY_VIBRATE
        };
        chosen = hp_pick_fallback(host_caps, chain, sizeof(chain));
        break;
    }
    case HAPTICS_EFFECT_NOTIFY_WARNING: {
        static const uint8_t chain[] = {
            HAPTICS_EFFECT_IMPACT_HEAVY, HAPTICS_EFFECT_IMPACT_MEDIUM,
            HAPTICS_EFFECT_LEGACY_VIBRATE
        };
        chosen = hp_pick_fallback(host_caps, chain, sizeof(chain));
        break;
    }
    case HAPTICS_EFFECT_NOTIFY_ERROR: {
        static const uint8_t chain[] = {
            HAPTICS_EFFECT_IMPACT_HEAVY, HAPTICS_EFFECT_IMPACT_MEDIUM,
            HAPTICS_EFFECT_LEGACY_VIBRATE
        };
        chosen = hp_pick_fallback(host_caps, chain, sizeof(chain));
        break;
    }
    case HAPTICS_EFFECT_LEGACY_PEEK: {
        static const uint8_t chain[] = {
            HAPTICS_EFFECT_IMPACT_LIGHT, HAPTICS_EFFECT_SELECTION,
            HAPTICS_EFFECT_IMPACT_MEDIUM
        };
        chosen = hp_pick_fallback(host_caps, chain, sizeof(chain));
        break;
    }
    case HAPTICS_EFFECT_LEGACY_POP: {
        static const uint8_t chain[] = {
            HAPTICS_EFFECT_IMPACT_MEDIUM, HAPTICS_EFFECT_IMPACT_HEAVY,
            HAPTICS_EFFECT_IMPACT_LIGHT, HAPTICS_EFFECT_LEGACY_VIBRATE
        };
        chosen = hp_pick_fallback(host_caps, chain, sizeof(chain));
        break;
    }
    case HAPTICS_EFFECT_LEGACY_NOPE: {
        static const uint8_t chain[] = {
            HAPTICS_EFFECT_NOTIFY_ERROR, HAPTICS_EFFECT_IMPACT_HEAVY,
            HAPTICS_EFFECT_IMPACT_MEDIUM, HAPTICS_EFFECT_LEGACY_VIBRATE
        };
        chosen = hp_pick_fallback(host_caps, chain, sizeof(chain));
        break;
    }
    case HAPTICS_EFFECT_LEGACY_VIBRATE: {
        static const uint8_t chain[] = {
            HAPTICS_EFFECT_IMPACT_HEAVY, HAPTICS_EFFECT_IMPACT_MEDIUM
        };
        chosen = hp_pick_fallback(host_caps, chain, sizeof(chain));
        break;
    }
    default:
        return HAPTICS_STATUS_INVALID;
    }

    if (chosen == HAPTICS_EFFECT_NONE) {
        return HAPTICS_STATUS_UNSUPPORTED;
    }

    if (resolved_out) *resolved_out = chosen;
    if (used_fallback_out) *used_fallback_out = 1;
    return HAPTICS_STATUS_FALLBACK;
}

/* ------------------------------------------------------------------ */
/* Wire codec (32 bytes, little-endian, strict validation)             */
/* ------------------------------------------------------------------ */

static int hp_validate_event(const haptics_event_t *ev) {
    uint32_t fbits;
    int is_fallback;
    int from_ss;
    if (!ev) return HAPTICS_WIRE_ERR_ARGS;
    if (ev->magic != HAPTICS_WIRE_MAGIC) return HAPTICS_WIRE_ERR_MAGIC;
    if (ev->version != HAPTICS_WIRE_VERSION) return HAPTICS_WIRE_ERR_VERSION;
    if ((ev->flags & (uint16_t)(~HAPTICS_FLAG_KNOWN_MASK)) != 0u) {
        return HAPTICS_WIRE_ERR_FLAGS;
    }
    if ((ev->flags & HAPTICS_FLAG_RESPECT_SYSTEM_SETTINGS) == 0u) {
        return HAPTICS_WIRE_ERR_FLAGS;
    }
    if (ev->reserved != 0u) return HAPTICS_WIRE_ERR_RESERVED;
    if (!hp_effect_valid(ev->effect) || !hp_effect_valid(ev->requested_effect)) {
        return HAPTICS_WIRE_ERR_EFFECT;
    }
    is_fallback = (ev->flags & HAPTICS_FLAG_FALLBACK) ? 1 : 0;
    if (is_fallback && ev->effect == ev->requested_effect) {
        return HAPTICS_WIRE_ERR_EFFECT;
    }
    if (!is_fallback && ev->effect != ev->requested_effect) {
        return HAPTICS_WIRE_ERR_EFFECT;
    }
    if (!hp_source_valid(ev->source)) return HAPTICS_WIRE_ERR_SOURCE;
    from_ss = (ev->flags & HAPTICS_FLAG_FROM_SYSTEM_SOUND) ? 1 : 0;
    if (from_ss != (ev->source == HAPTICS_SOURCE_SYSTEM_SOUND ? 1 : 0)) {
        return HAPTICS_WIRE_ERR_FLAGS;
    }
    fbits = hp_f32_to_bits(ev->intensity);
    if (fbits > HP_F32_ONE_BITS) return HAPTICS_WIRE_ERR_INTENSITY;
    if (ev->duration_ms > HAPTICS_MAX_DURATION_MS) return HAPTICS_WIRE_ERR_DURATION;
    if (ev->timestamp_ns < 0) return HAPTICS_WIRE_ERR_TIMESTAMP;
    return HAPTICS_WIRE_OK;
}

size_t haptics_encode_event(uint8_t *out, size_t cap,
                            const haptics_event_t *ev) {
    if (!out || !ev || cap < HAPTICS_WIRE_SIZE) return 0;
    if (hp_validate_event(ev) != HAPTICS_WIRE_OK) return 0;

    hp_wr_u32le(out + 0, ev->magic);
    hp_wr_u16le(out + 4, ev->version);
    hp_wr_u16le(out + 6, ev->flags);
    out[8] = ev->effect;
    out[9] = ev->requested_effect;
    out[10] = ev->source;
    out[11] = ev->reserved;
    hp_wr_u32le(out + 12, hp_f32_to_bits(ev->intensity));
    hp_wr_u32le(out + 16, ev->duration_ms);
    hp_wr_u32le(out + 20, ev->seq);
    hp_wr_u64le(out + 24, hp_i64_to_u64(ev->timestamp_ns));
    return HAPTICS_WIRE_SIZE;
}

int haptics_decode_event(const uint8_t *buf, size_t len,
                         haptics_event_t *out) {
    haptics_event_t tmp;
    uint32_t fbits;
    int rc;
    if (!buf || !out) return HAPTICS_WIRE_ERR_ARGS;
    if (len != HAPTICS_WIRE_SIZE) return HAPTICS_WIRE_ERR_LENGTH;

    tmp.magic = hp_rd_u32le(buf + 0);
    tmp.version = hp_rd_u16le(buf + 4);
    tmp.flags = hp_rd_u16le(buf + 6);
    tmp.effect = buf[8];
    tmp.requested_effect = buf[9];
    tmp.source = buf[10];
    tmp.reserved = buf[11];
    fbits = hp_rd_u32le(buf + 12);
    tmp.intensity = hp_bits_to_f32(fbits);
    tmp.duration_ms = hp_rd_u32le(buf + 16);
    tmp.seq = hp_rd_u32le(buf + 20);
    tmp.timestamp_ns = hp_u64_to_i64(hp_rd_u64le(buf + 24));

    rc = hp_validate_event(&tmp);
    if (rc != HAPTICS_WIRE_OK) return rc;

    hp_copy_event(out, &tmp);
    return HAPTICS_WIRE_OK;
}

/* ------------------------------------------------------------------ */
/* Rate limiting (caller holds g_lock)                                 */
/* ------------------------------------------------------------------ */

static int hp_rate_limit_check_locked(haptics_effect_t requested, int64_t now_ns) {
    if (g_min_interval_ns > 0ULL && g_has_last_ts) {
        if (now_ns < g_last_ts_ns) return 1;
        if ((uint64_t)(now_ns - g_last_ts_ns) < g_min_interval_ns) return 1;
    }

    if (requested == HAPTICS_EFFECT_SELECTION &&
        g_selection_interval_ns > 0ULL && g_has_last_sel_ts) {
        if (now_ns < g_last_sel_ts_ns) return 1;
        if ((uint64_t)(now_ns - g_last_sel_ts_ns) < g_selection_interval_ns) {
            return 1;
        }
    }

    if (g_max_per_sec > 0u) {
        while (g_burst_count > 0u) {
            int64_t oldest = g_burst_ts[g_burst_head];
            if (now_ns >= oldest &&
                (uint64_t)(now_ns - oldest) >= HP_ONE_SECOND_NS) {
                g_burst_head = (g_burst_head + 1u) % HAPTICS_BURST_RING_CAP;
                g_burst_count--;
            } else {
                break;
            }
        }
        if (g_burst_count >= g_max_per_sec) return 1;
    }

    return 0;
}

static void hp_rate_limit_commit_locked(haptics_effect_t requested, int64_t now_ns) {
    g_has_last_ts = 1;
    g_last_ts_ns = now_ns;

    if (requested == HAPTICS_EFFECT_SELECTION) {
        g_has_last_sel_ts = 1;
        g_last_sel_ts_ns = now_ns;
    }

    if (g_max_per_sec > 0u) {
        if (g_burst_count >= HAPTICS_BURST_RING_CAP) {
            g_burst_head = (g_burst_head + 1u) % HAPTICS_BURST_RING_CAP;
            g_burst_count--;
        }
        {
            uint32_t tail = (g_burst_head + g_burst_count) % HAPTICS_BURST_RING_CAP;
            g_burst_ts[tail] = now_ns;
            g_burst_count++;
        }
    }
}

/* ------------------------------------------------------------------ */
/* Trigger pipeline                                                    */
/* ------------------------------------------------------------------ */

#define HP_XPORT_NONE      0
#define HP_XPORT_SINK      1
#define HP_XPORT_TEST_OPS  2
#define HP_XPORT_PRESENTER 3

haptics_status_t haptics_trigger(haptics_effect_t effect,
                                 double intensity,
                                 haptics_source_t source,
                                 uint16_t extra_flags,
                                 haptics_event_t *emitted_out) {
    haptics_effect_t resolved = HAPTICS_EFFECT_NONE;
    int used_fallback = 0;
    haptics_status_t rstatus;
    int64_t now_ns;
    float clamped;
    haptics_event_t ev;
    uint8_t wire[HAPTICS_WIRE_SIZE];
    int trace;
    int observe;
    int xport = HP_XPORT_NONE;
    haptics_sink_fn sink = NULL;
    void *sink_ctx = NULL;
    int send_rc = -1;
    int expected_ss;

    /* 1. Validate arguments strictly (flag/source consistency). */
    expected_ss = (source == HAPTICS_SOURCE_SYSTEM_SOUND) ? 1 : 0;
    if (!hp_effect_valid((uint32_t)effect) ||
        !hp_source_valid((uint32_t)source) ||
        (extra_flags & (uint16_t)(~HAPTICS_FLAG_KNOWN_MASK)) != 0u ||
        (extra_flags & HAPTICS_FLAG_FALLBACK) != 0u ||
        (((extra_flags & HAPTICS_FLAG_FROM_SYSTEM_SOUND) != 0u) && !expected_ss)) {
        hp_lock_acquire();
        hp_ensure_defaults_locked();
        g_stats.invalid_count++;
        hp_lock_release();
        return HAPTICS_STATUS_INVALID;
    }

    now_ns = hp_now_ns();
    if (now_ns < 0) now_ns = 0;

    hp_lock_acquire();
    hp_ensure_defaults_locked();
    trace = g_trace;
    observe = g_observe_only;

    /* 2. Check guest and host (Android system setting) enable state. */
    if (!g_enabled || !g_host_enabled) {
        g_stats.disabled_count++;
        hp_lock_release();
        hp_trace_event(trace, "disabled", effect, HAPTICS_EFFECT_NONE, 0.0f, 0u);
        return HAPTICS_STATUS_DISABLED;
    }

    /* 3. In active mode, verify a real transport exists before resolving
     *    capabilities, consuming rate-limit quota, or reporting success. */
    if (!observe) {
        if (g_sink != NULL) {
            xport = HP_XPORT_SINK;
            sink = g_sink;
            sink_ctx = g_sink_ctx;
        }
#ifdef HAPTICS_HOST_TEST
        else if (g_test_ops && g_test_ops->send_packet_fn != NULL) {
            xport = HP_XPORT_TEST_OPS;
        }
#endif
        else {
            /* Release lock while querying present.c to preserve lock ordering
             * (never acquire present.c g_lock while holding haptics g_lock). */
            hp_lock_release();
            if (!hp_presenter_connected()) {
                hp_lock_acquire();
                g_stats.no_transport_count++;
                hp_lock_release();
                hp_trace_event(trace, "no_transport", effect, HAPTICS_EFFECT_NONE, 0.0f, 0u);
                return HAPTICS_STATUS_NO_TRANSPORT;
            }
            if (!hp_presenter_supports_haptics()) {
                hp_lock_acquire();
                g_stats.unsupported_count++;
                hp_lock_release();
                hp_trace_event(trace, "peer_unsupported", effect, HAPTICS_EFFECT_NONE, 0.0f, 0u);
                return HAPTICS_STATUS_UNSUPPORTED;
            }
            xport = HP_XPORT_PRESENTER;
            hp_lock_acquire();
            /* Re-check enabled state after brief unlock. */
            if (!g_enabled || !g_host_enabled) {
                g_stats.disabled_count++;
                hp_lock_release();
                return HAPTICS_STATUS_DISABLED;
            }
        }
    }

    /* 4. Negotiate requested effect against host capability mask. */
    rstatus = haptics_resolve_effect(effect, g_host_caps, &resolved, &used_fallback);
    if (rstatus == HAPTICS_STATUS_UNSUPPORTED) {
        g_stats.unsupported_count++;
        hp_lock_release();
        hp_trace_event(trace, "unsupported", effect, HAPTICS_EFFECT_NONE, 0.0f, 0u);
        return HAPTICS_STATUS_UNSUPPORTED;
    }
    if (rstatus != HAPTICS_STATUS_OK && rstatus != HAPTICS_STATUS_FALLBACK) {
        g_stats.invalid_count++;
        hp_lock_release();
        return HAPTICS_STATUS_INVALID;
    }

    /* 5. Apply rate limiting atomically under g_lock. */
    if (hp_rate_limit_check_locked(effect, now_ns)) {
        g_stats.rate_limited_count++;
        hp_lock_release();
        hp_trace_event(trace, "rate_limited", effect, resolved, 0.0f, 0u);
        return HAPTICS_STATUS_RATE_LIMITED;
    }

    /* 6. Build and wire-encode the versioned packet. */
    clamped = haptics_clamp_intensity(intensity);
    ev.magic = HAPTICS_WIRE_MAGIC;
    ev.version = HAPTICS_WIRE_VERSION;
    ev.flags = (uint16_t)(extra_flags |
                          HAPTICS_FLAG_RESPECT_SYSTEM_SETTINGS |
                          (expected_ss ? HAPTICS_FLAG_FROM_SYSTEM_SOUND : 0u) |
                          (used_fallback ? HAPTICS_FLAG_FALLBACK : 0u));
    ev.effect = (uint8_t)resolved;
    ev.requested_effect = (uint8_t)effect;
    ev.source = (uint8_t)source;
    ev.reserved = 0u;
    ev.intensity = clamped;
    ev.duration_ms = haptics_default_duration_ms(resolved);
    ev.seq = ++g_seq;
    ev.timestamp_ns = now_ns;

    if (haptics_encode_event(wire, sizeof(wire), &ev) != HAPTICS_WIRE_SIZE) {
        g_stats.invalid_count++;
        hp_lock_release();
        return HAPTICS_STATUS_INVALID;
    }

    hp_rate_limit_commit_locked(effect, now_ns);

    /* Observe-only mode records telemetry without claiming physical vibration. */
    if (observe) {
        g_stats.observed_count++;
        hp_lock_release();
        if (emitted_out) hp_copy_event(emitted_out, &ev);
        hp_trace_event(trace, "observe", effect, resolved, clamped, ev.flags);
        return HAPTICS_STATUS_OBSERVED;
    }

    hp_lock_release();

    /* 7. Dispatch packet outside g_lock to prevent lock-order inversions. */
    if (xport == HP_XPORT_SINK) {
        send_rc = sink(wire, sizeof(wire), &ev, sink_ctx);
    }
#ifdef HAPTICS_HOST_TEST
    else if (xport == HP_XPORT_TEST_OPS) {
        send_rc = g_test_ops->send_packet_fn(wire, sizeof(wire), &ev);
    }
#endif
    else if (xport == HP_XPORT_PRESENTER) {
        send_rc = hp_presenter_send_haptic(wire, sizeof(wire));
    }

    if (emitted_out) {
        hp_copy_event(emitted_out, &ev);
    }

    if (send_rc == -2 && xport == HP_XPORT_PRESENTER) {
        hp_lock_acquire();
        g_stats.unsupported_count++;
        hp_lock_release();
        hp_trace_event(trace, "peer_unsupported", effect, resolved, clamped, ev.flags);
        return HAPTICS_STATUS_UNSUPPORTED;
    }

    if (send_rc != 0) {
        hp_lock_acquire();
        g_stats.send_error_count++;
        hp_lock_release();
        hp_trace_event(trace, "send_error", effect, resolved, clamped, ev.flags);
        return HAPTICS_STATUS_SEND_ERROR;
    }

    hp_lock_acquire();
    g_stats.emitted_count++;
    g_stats.per_effect[resolved]++;
    if (used_fallback) {
        g_stats.fallback_count++;
    }
    hp_lock_release();
    hp_trace_event(trace, "emit", effect, resolved, clamped, ev.flags);
    return used_fallback ? HAPTICS_STATUS_FALLBACK : HAPTICS_STATUS_OK;
}

haptics_status_t haptics_trigger_impact(int64_t ui_style, double intensity) {
    haptics_effect_t eff = haptics_from_ui_impact_style(ui_style);
    return haptics_trigger(eff, intensity, HAPTICS_SOURCE_IMPACT, 0u, NULL);
}

haptics_status_t haptics_trigger_selection(void) {
    return haptics_trigger(HAPTICS_EFFECT_SELECTION, 1.0,
                           HAPTICS_SOURCE_SELECTION, 0u, NULL);
}

haptics_status_t haptics_trigger_notification(int64_t ui_type) {
    haptics_effect_t eff = haptics_from_ui_notification_type(ui_type);
    return haptics_trigger(eff, 1.0, HAPTICS_SOURCE_NOTIFICATION, 0u, NULL);
}

haptics_status_t haptics_trigger_system_sound(uint32_t sound_id) {
    haptics_effect_t eff = haptics_from_system_sound_id(sound_id);
    double intensity = 1.0;
    if (eff == HAPTICS_EFFECT_LEGACY_PEEK) intensity = 0.6;
    else if (eff == HAPTICS_EFFECT_LEGACY_POP) intensity = 0.85;
    else if (eff == HAPTICS_EFFECT_LEGACY_NOPE) intensity = 0.9;
    return haptics_trigger(eff, intensity, HAPTICS_SOURCE_SYSTEM_SOUND,
                           HAPTICS_FLAG_FROM_SYSTEM_SOUND, NULL);
}

haptics_status_t haptics_trigger_corehaptics_transient(double intensity,
                                                       double sharpness) {
    float ci = haptics_clamp_intensity(intensity);
    float cs = haptics_clamp_intensity(sharpness);
    haptics_effect_t eff;
    if (cs < 0.35f) {
        eff = HAPTICS_EFFECT_IMPACT_SOFT;
    } else if (cs >= 0.75f) {
        eff = HAPTICS_EFFECT_IMPACT_RIGID;
    } else if (ci < 0.40f) {
        eff = HAPTICS_EFFECT_IMPACT_LIGHT;
    } else if (ci < 0.75f) {
        eff = HAPTICS_EFFECT_IMPACT_MEDIUM;
    } else {
        eff = HAPTICS_EFFECT_IMPACT_HEAVY;
    }
    return haptics_trigger(eff, (double)ci, HAPTICS_SOURCE_CORE_HAPTICS, 0u, NULL);
}

/* ------------------------------------------------------------------ */
/* UIKit ObjC method hooks (arm64e ABI verified against 23G90)         */
/* ------------------------------------------------------------------ */

typedef void (*hp_void_msg_t)(void *self, void *cmd);
typedef void (*hp_double_msg_t)(void *self, void *cmd, double v);
typedef void (*hp_point_msg_t)(void *self, void *cmd, haptics_point_t pt);
typedef void (*hp_double_point_msg_t)(void *self, void *cmd, double v, haptics_point_t pt);
typedef void (*hp_i64_msg_t)(void *self, void *cmd, int64_t v);
typedef void (*hp_i64_point_msg_t)(void *self, void *cmd, int64_t v, haptics_point_t pt);

static int64_t hp_read_impact_style(void *self) {
    intptr_t off = __atomic_load_n(&g_impact_style_offset, __ATOMIC_ACQUIRE);
    if (!self || off < 0) return -1;
    return *(const int64_t *)((const uint8_t *)self + off);
}

static void hp_hook_impact(void *self, void *cmd) {
    hp_void_msg_t orig = (hp_void_msg_t)__atomic_load_n(&g_orig_impact, __ATOMIC_ACQUIRE);
    uint64_t tid = hp_current_tid();
    if (hp_reent_enter(tid) && self) {
        (void)haptics_trigger_impact(hp_read_impact_style(self), 1.0);
    }
    if (orig) orig(self, cmd);
    hp_reent_leave(tid);
}

static void hp_hook_impact_intensity(void *self, void *cmd, double intensity) {
    hp_double_msg_t orig =
        (hp_double_msg_t)__atomic_load_n(&g_orig_impact_intensity, __ATOMIC_ACQUIRE);
    uint64_t tid = hp_current_tid();
    if (hp_reent_enter(tid) && self) {
        (void)haptics_trigger_impact(hp_read_impact_style(self), intensity);
    }
    if (orig) orig(self, cmd, intensity);
    hp_reent_leave(tid);
}

static void hp_hook_impact_location(void *self, void *cmd, haptics_point_t loc) {
    hp_point_msg_t orig =
        (hp_point_msg_t)__atomic_load_n(&g_orig_impact_location, __ATOMIC_ACQUIRE);
    uint64_t tid = hp_current_tid();
    if (hp_reent_enter(tid) && self) {
        (void)haptics_trigger_impact(hp_read_impact_style(self), 1.0);
    }
    if (orig) orig(self, cmd, loc);
    hp_reent_leave(tid);
}

static void hp_hook_impact_intensity_location(void *self, void *cmd,
                                              double intensity, haptics_point_t loc) {
    hp_double_point_msg_t orig =
        (hp_double_point_msg_t)__atomic_load_n(&g_orig_impact_intensity_location, __ATOMIC_ACQUIRE);
    uint64_t tid = hp_current_tid();
    if (hp_reent_enter(tid) && self) {
        (void)haptics_trigger_impact(hp_read_impact_style(self), intensity);
    }
    if (orig) orig(self, cmd, intensity, loc);
    hp_reent_leave(tid);
}

static void hp_hook_selection(void *self, void *cmd) {
    hp_void_msg_t orig = (hp_void_msg_t)__atomic_load_n(&g_orig_selection, __ATOMIC_ACQUIRE);
    uint64_t tid = hp_current_tid();
    if (hp_reent_enter(tid) && self) {
        (void)haptics_trigger_selection();
    }
    if (orig) orig(self, cmd);
    hp_reent_leave(tid);
}

static void hp_hook_selection_location(void *self, void *cmd, haptics_point_t loc) {
    hp_point_msg_t orig =
        (hp_point_msg_t)__atomic_load_n(&g_orig_selection_location, __ATOMIC_ACQUIRE);
    uint64_t tid = hp_current_tid();
    if (hp_reent_enter(tid) && self) {
        (void)haptics_trigger_selection();
    }
    if (orig) orig(self, cmd, loc);
    hp_reent_leave(tid);
}

static void hp_hook_notification(void *self, void *cmd, int64_t type) {
    hp_i64_msg_t orig =
        (hp_i64_msg_t)__atomic_load_n(&g_orig_notification, __ATOMIC_ACQUIRE);
    uint64_t tid = hp_current_tid();
    if (hp_reent_enter(tid) && self) {
        (void)haptics_trigger_notification(type);
    }
    if (orig) orig(self, cmd, type);
    hp_reent_leave(tid);
}

static void hp_hook_notification_location(void *self, void *cmd,
                                          int64_t type, haptics_point_t loc) {
    hp_i64_point_msg_t orig =
        (hp_i64_point_msg_t)__atomic_load_n(&g_orig_notification_location, __ATOMIC_ACQUIRE);
    uint64_t tid = hp_current_tid();
    if (hp_reent_enter(tid) && self) {
        (void)haptics_trigger_notification(type);
    }
    if (orig) orig(self, cmd, type, loc);
    hp_reent_leave(tid);
}

/* ------------------------------------------------------------------ */
/* Hook installation and lifecycle                                     */
/* ------------------------------------------------------------------ */

static int hp_ensure_syms_installer(void) {
    if (g_syms_resolved) return 0;
    hp_objc_getClass = (void *(*)(const char *))hp_sign_fn(hp_dlsym("objc_getClass"));
    hp_sel_registerName = (void *(*)(const char *))hp_sign_fn(hp_dlsym("sel_registerName"));
    hp_class_getInstanceMethod =
        (void *(*)(void *, void *))hp_sign_fn(hp_dlsym("class_getInstanceMethod"));
    hp_method_getImplementation =
        (void *(*)(void *))hp_sign_fn(hp_dlsym("method_getImplementation"));
    hp_method_setImplementation =
        (void *(*)(void *, void *))hp_sign_fn(hp_dlsym("method_setImplementation"));
    hp_class_getInstanceVariable =
        (void *(*)(void *, const char *))hp_sign_fn(hp_dlsym("class_getInstanceVariable"));
    hp_ivar_getOffset =
        (intptr_t (*)(void *))hp_sign_fn(hp_dlsym("ivar_getOffset"));

    if (!hp_objc_getClass || !hp_sel_registerName ||
        !hp_class_getInstanceMethod || !hp_method_setImplementation) {
        return -1;
    }
    g_syms_resolved = 1;
    return 0;
}

static int hp_swizzle(void *cls, const char *sel_name, void *hook_fn,
                      void **orig_out) {
    void *sel;
    void *m;
    void *wrapper;
    void *orig;
    if (!cls || !sel_name || !hook_fn || !orig_out) return 0;
    sel = hp_sel_registerName(sel_name);
    if (!sel) return 0;
    m = hp_class_getInstanceMethod(cls, sel);
    if (!m) return 0;
    wrapper = hp_sign_fn(hook_fn);
    /* Store the PAC-signed original IMP before swapping so concurrent
     * callers on other threads never observe a NULL original IMP. */
    if (hp_method_getImplementation) {
        void *pre = hp_sign_fn(hp_method_getImplementation(m));
        if (!pre || pre == wrapper) return 0;
        __atomic_store_n(orig_out, pre, __ATOMIC_RELEASE);
    }
    orig = hp_sign_fn(hp_method_setImplementation(m, wrapper));
    if (!orig) return 0;
    if (orig != wrapper) {
        __atomic_store_n(orig_out, orig, __ATOMIC_RELEASE);
    }
    return 1;
}

int haptics_install_hooks(void) {
    void *cls_impact;
    void *cls_sel;
    void *cls_notif;
    int installed = 0;
    int expected = HP_HOOKS_IDLE;

    if (__atomic_load_n(&g_hooks_state, __ATOMIC_ACQUIRE) == HP_HOOKS_INSTALLED) {
        return 0;
    }

    /* Serialize installation via lock-free state CAS so we NEVER hold the
     * spinlock g_lock across ObjC runtime calls (objc_getClass,
     * method_setImplementation, dlsym), preventing lock-order deadlocks
     * with libobjc's runtimeLock or concurrent haptics_trigger() calls. */
    if (!__atomic_compare_exchange_n(&g_hooks_state, &expected, HP_HOOKS_INSTALLING,
                                     0, __ATOMIC_ACQUIRE, __ATOMIC_ACQUIRE)) {
        return (expected == HP_HOOKS_INSTALLED) ? 0 : -1;
    }

    hp_lock_acquire();
    hp_ensure_defaults_locked();
    if (hp_streq1(hp_getenv("IOSWINE_NO_HAPTICS"), '1') ||
        hp_streq1(hp_getenv("IOSWINE_HAPTICS"), '0')) {
        g_enabled = 0;
        __atomic_store_n(&g_env_disabled, 1, __ATOMIC_RELEASE);
        hp_lock_release();
        __atomic_store_n(&g_hooks_state, HP_HOOKS_IDLE, __ATOMIC_RELEASE);
        hp_log_str("[haptics] hooks disabled by env\n");
        return -1;
    }
    hp_lock_release();

    if (hp_ensure_syms_installer() != 0) {
        __atomic_store_n(&g_hooks_state, HP_HOOKS_IDLE, __ATOMIC_RELEASE);
        hp_log_str("[haptics] hooks unavailable (missing ObjC runtime symbols)\n");
        return -1;
    }

    cls_impact = hp_objc_getClass("UIImpactFeedbackGenerator");
    if (cls_impact) {
        intptr_t style_off = -1;
        if (hp_class_getInstanceVariable && hp_ivar_getOffset) {
            void *ivar = hp_class_getInstanceVariable(cls_impact, "_style");
            if (ivar) {
                style_off = hp_ivar_getOffset(ivar);
            }
        }
        /* Only fall back to the hard-coded 0xa8 offset if the mapped dyld
         * shared cache UUID matches pinned 23G90. Never read an unverified
         * offset on an unknown iOS cache. */
        if (style_off < 0 && hp_cache_uuid_matches_23g90()) {
            style_off = HP_IMPACT_STYLE_OFFSET_23G90;
        }
        __atomic_store_n(&g_impact_style_offset, style_off, __ATOMIC_RELEASE);
        if (style_off >= 0) {
            installed += hp_swizzle(cls_impact, "impactOccurred",
                                    (void *)hp_hook_impact, &g_orig_impact);
            installed += hp_swizzle(cls_impact, "impactOccurredWithIntensity:",
                                    (void *)hp_hook_impact_intensity,
                                    &g_orig_impact_intensity);
            installed += hp_swizzle(cls_impact, "impactOccurredAtLocation:",
                                    (void *)hp_hook_impact_location,
                                    &g_orig_impact_location);
            installed += hp_swizzle(cls_impact, "impactOccurredWithIntensity:atLocation:",
                                    (void *)hp_hook_impact_intensity_location,
                                    &g_orig_impact_intensity_location);
        } else {
            hp_log_str("[haptics] skipping UIImpactFeedbackGenerator: _style ivar missing and DSC UUID mismatch\n");
        }
    }

    cls_sel = hp_objc_getClass("UISelectionFeedbackGenerator");
    if (cls_sel) {
        installed += hp_swizzle(cls_sel, "selectionChanged",
                                (void *)hp_hook_selection, &g_orig_selection);
        installed += hp_swizzle(cls_sel, "selectionChangedAtLocation:",
                                (void *)hp_hook_selection_location,
                                &g_orig_selection_location);
    }

    cls_notif = hp_objc_getClass("UINotificationFeedbackGenerator");
    if (cls_notif) {
        installed += hp_swizzle(cls_notif, "notificationOccurred:",
                                (void *)hp_hook_notification,
                                &g_orig_notification);
        installed += hp_swizzle(cls_notif, "notificationOccurred:atLocation:",
                                (void *)hp_hook_notification_location,
                                &g_orig_notification_location);
    }

    if (installed == 0) {
        __atomic_store_n(&g_hooks_state, HP_HOOKS_IDLE, __ATOMIC_RELEASE);
        hp_log_str("[haptics] no UIKit feedback generator classes found\n");
        return -1;
    }

    __atomic_store_n(&g_hooks_state, HP_HOOKS_INSTALLED, __ATOMIC_RELEASE);
    hp_log_str("[haptics] UIKit feedback generator hooks installed\n");
    return 0;
}

int haptics_hooks_installed(void) {
    return (__atomic_load_n(&g_hooks_state, __ATOMIC_ACQUIRE) == HP_HOOKS_INSTALLED) ? 1 : 0;
}

int haptics_init(void) {
    int bridge;
    int observe;

    if (__atomic_load_n(&g_hooks_state, __ATOMIC_ACQUIRE) == HP_HOOKS_INSTALLED) return 0;
    if (__atomic_load_n(&g_env_disabled, __ATOMIC_ACQUIRE)) return -1;

    hp_lock_acquire();
    hp_ensure_defaults_locked();
    if (!g_env_checked) {
        g_env_checked = 1;
        if (hp_streq1(hp_getenv("IOSWINE_NO_HAPTICS"), '1') ||
            hp_streq1(hp_getenv("IOSWINE_HAPTICS"), '0')) {
            g_enabled = 0;
            g_observe_only = 0;
            __atomic_store_n(&g_env_disabled, 1, __ATOMIC_RELEASE);
            hp_lock_release();
            return -1;
        }
        bridge = hp_streq1(hp_getenv("IOSWINE_HAPTICS"), '1');
        observe = hp_streq1(hp_getenv("IOSWINE_HAPTICS_OBSERVE"), '1');
        g_trace = hp_streq1(hp_getenv("IOSWINE_HAPTICS_TRACE"), '1');
        if (!bridge && !observe) {
            g_enabled = 0;
            g_observe_only = 0;
            __atomic_store_n(&g_env_disabled, 1, __ATOMIC_RELEASE);
            hp_lock_release();
            return -1;
        }
        g_enabled = 1;
        g_observe_only = (!bridge && observe) ? 1 : 0;
    }
    if (__atomic_load_n(&g_env_disabled, __ATOMIC_ACQUIRE)) {
        hp_lock_release();
        return -1;
    }
    hp_lock_release();

    /* Retryable until UIKitCore loads its feedback generator classes. */
    return haptics_install_hooks();
}

void haptics_on_presenter_ready(uint32_t ready_flags) {
    hp_lock_acquire();
    hp_ensure_defaults_locked();
    if ((ready_flags & HP_READY_FLAG_HAPTICS) != 0u) {
        g_host_enabled = 1;
        g_host_caps = (ready_flags & HP_READY_HAPTIC_CAPS_MASK) & HAPTICS_CAP_ALL;
    } else {
        /* Older peer: advertised READY.flags=0. Suppress haptic sends cleanly. */
        g_host_caps = HAPTICS_CAP_NONE;
    }
    hp_lock_release();
    (void)haptics_init();
}

void haptics_on_presenter_disconnected(void) {
    hp_lock_acquire();
    hp_ensure_defaults_locked();
    g_host_caps = HAPTICS_CAP_NONE;
    hp_lock_release();
}

void haptics_tick(void) {
    if (__atomic_load_n(&g_hooks_state, __ATOMIC_ACQUIRE) == HP_HOOKS_INSTALLED) return;
    if (__atomic_load_n(&g_env_disabled, __ATOMIC_ACQUIRE)) return;
    (void)haptics_init();
}

void haptics_set_enabled(int enabled) {
    hp_lock_acquire();
    hp_ensure_defaults_locked();
    g_enabled = enabled ? 1 : 0;
    hp_lock_release();
}

int haptics_is_enabled(void) {
    int r;
    hp_lock_acquire();
    hp_ensure_defaults_locked();
    r = g_enabled;
    hp_lock_release();
    return r;
}

void haptics_set_host_enabled(int enabled) {
    hp_lock_acquire();
    hp_ensure_defaults_locked();
    g_host_enabled = enabled ? 1 : 0;
    hp_lock_release();
}

int haptics_host_enabled(void) {
    int r;
    hp_lock_acquire();
    hp_ensure_defaults_locked();
    r = g_host_enabled;
    hp_lock_release();
    return r;
}

void haptics_set_host_caps(uint32_t caps_mask) {
    hp_lock_acquire();
    hp_ensure_defaults_locked();
    g_host_caps = caps_mask & HAPTICS_CAP_ALL;
    hp_lock_release();
}

uint32_t haptics_get_host_caps(void) {
    uint32_t r;
    hp_lock_acquire();
    hp_ensure_defaults_locked();
    r = g_host_caps;
    hp_lock_release();
    return r;
}

void haptics_set_rate_limit(uint64_t min_interval_ns,
                            uint64_t selection_interval_ns,
                            uint32_t max_per_sec) {
    hp_lock_acquire();
    hp_ensure_defaults_locked();
    if (max_per_sec > HAPTICS_BURST_RING_CAP) {
        max_per_sec = HAPTICS_BURST_RING_CAP;
    }
    g_min_interval_ns = min_interval_ns;
    g_selection_interval_ns = selection_interval_ns;
    g_max_per_sec = max_per_sec;
    hp_lock_release();
}

void haptics_set_sink(haptics_sink_fn sink, void *ctx) {
    hp_lock_acquire();
    hp_ensure_defaults_locked();
    g_sink = sink;
    g_sink_ctx = ctx;
    hp_lock_release();
}

static void hp_reset_stats_locked(void) {
    uint32_t i;
    g_stats.emitted_count = 0;
    g_stats.observed_count = 0;
    g_stats.fallback_count = 0;
    g_stats.rate_limited_count = 0;
    g_stats.unsupported_count = 0;
    g_stats.disabled_count = 0;
    g_stats.invalid_count = 0;
    g_stats.send_error_count = 0;
    g_stats.no_transport_count = 0;
    for (i = 0; i <= HAPTICS_EFFECT_MAX; i++) {
        g_stats.per_effect[i] = 0;
    }
}

void haptics_get_stats(haptics_stats_t *out) {
    uint32_t i;
    if (!out) return;
    hp_lock_acquire();
    out->emitted_count = g_stats.emitted_count;
    out->observed_count = g_stats.observed_count;
    out->fallback_count = g_stats.fallback_count;
    out->rate_limited_count = g_stats.rate_limited_count;
    out->unsupported_count = g_stats.unsupported_count;
    out->disabled_count = g_stats.disabled_count;
    out->invalid_count = g_stats.invalid_count;
    out->send_error_count = g_stats.send_error_count;
    out->no_transport_count = g_stats.no_transport_count;
    for (i = 0; i <= HAPTICS_EFFECT_MAX; i++) {
        out->per_effect[i] = g_stats.per_effect[i];
    }
    hp_lock_release();
}

void haptics_reset_stats(void) {
    hp_lock_acquire();
    hp_reset_stats_locked();
    hp_lock_release();
}

/* ------------------------------------------------------------------ */
/* Host test helpers                                                   */
/* ------------------------------------------------------------------ */

#ifdef HAPTICS_HOST_TEST
void haptics_test_configure(const haptics_test_ops_t *ops) {
    hp_lock_acquire();
    g_test_ops = ops;
    hp_lock_release();
}

void haptics_test_reset(void) {
    uint32_t i;
    hp_lock_acquire();
    g_defaults_inited = 0;
    g_env_checked = 0;
    __atomic_store_n(&g_env_disabled, 0, __ATOMIC_RELEASE);
    g_enabled = 0;
    g_observe_only = 0;
    g_host_enabled = 0;
    g_trace = 0;
    g_host_caps = 0;
    g_min_interval_ns = 0;
    g_selection_interval_ns = 0;
    g_max_per_sec = 0;
    g_has_last_ts = 0;
    g_last_ts_ns = 0;
    g_has_last_sel_ts = 0;
    g_last_sel_ts_ns = 0;
    g_burst_head = 0;
    g_burst_count = 0;
    for (i = 0; i < HAPTICS_BURST_RING_CAP; i++) {
        g_burst_ts[i] = 0;
    }
    g_seq = 0;
    hp_reset_stats_locked();
    g_sink = NULL;
    g_sink_ctx = NULL;
    g_syms_resolved = 0;
    __atomic_store_n(&g_hooks_state, HP_HOOKS_IDLE, __ATOMIC_RELEASE);
    hp_objc_getClass = NULL;
    hp_sel_registerName = NULL;
    hp_class_getInstanceMethod = NULL;
    hp_method_getImplementation = NULL;
    hp_method_setImplementation = NULL;
    hp_class_getInstanceVariable = NULL;
    hp_ivar_getOffset = NULL;
    __atomic_store_n(&g_impact_style_offset, (intptr_t)-1, __ATOMIC_RELEASE);
    __atomic_store_n(&g_orig_impact, NULL, __ATOMIC_RELEASE);
    __atomic_store_n(&g_orig_impact_intensity, NULL, __ATOMIC_RELEASE);
    __atomic_store_n(&g_orig_impact_location, NULL, __ATOMIC_RELEASE);
    __atomic_store_n(&g_orig_impact_intensity_location, NULL, __ATOMIC_RELEASE);
    __atomic_store_n(&g_orig_selection, NULL, __ATOMIC_RELEASE);
    __atomic_store_n(&g_orig_selection_location, NULL, __ATOMIC_RELEASE);
    __atomic_store_n(&g_orig_notification, NULL, __ATOMIC_RELEASE);
    __atomic_store_n(&g_orig_notification_location, NULL, __ATOMIC_RELEASE);
    for (i = 0; i < HP_RECURSION_SLOTS; i++) {
        g_reent_slots[i].tid = 0ULL;
        g_reent_slots[i].depth = 0u;
    }
    hp_lock_release();
}

void *haptics_test_imp_impact(void) {
    return __atomic_load_n(&g_orig_impact, __ATOMIC_ACQUIRE) ? (void *)hp_hook_impact : NULL;
}

void *haptics_test_imp_impact_intensity(void) {
    return __atomic_load_n(&g_orig_impact_intensity, __ATOMIC_ACQUIRE) ? (void *)hp_hook_impact_intensity : NULL;
}

void *haptics_test_imp_impact_location(void) {
    return __atomic_load_n(&g_orig_impact_location, __ATOMIC_ACQUIRE) ? (void *)hp_hook_impact_location : NULL;
}

void *haptics_test_imp_impact_intensity_location(void) {
    return __atomic_load_n(&g_orig_impact_intensity_location, __ATOMIC_ACQUIRE) ? (void *)hp_hook_impact_intensity_location : NULL;
}

void *haptics_test_imp_selection(void) {
    return __atomic_load_n(&g_orig_selection, __ATOMIC_ACQUIRE) ? (void *)hp_hook_selection : NULL;
}

void *haptics_test_imp_selection_location(void) {
    return __atomic_load_n(&g_orig_selection_location, __ATOMIC_ACQUIRE) ? (void *)hp_hook_selection_location : NULL;
}

void *haptics_test_imp_notification(void) {
    return __atomic_load_n(&g_orig_notification, __ATOMIC_ACQUIRE) ? (void *)hp_hook_notification : NULL;
}

void *haptics_test_imp_notification_location(void) {
    return __atomic_load_n(&g_orig_notification_location, __ATOMIC_ACQUIRE) ? (void *)hp_hook_notification_location : NULL;
}
#endif /* HAPTICS_HOST_TEST */
