/*
 * haptics_test.c - Host unit tests for libsystem_kernel/src/haptics.c.
 *
 * Build & run plain + ASan/UBSan on Linux host:
 *   cc -std=c11 -Wall -Wextra -Werror -O1 -g -DHAPTICS_HOST_TEST=1 \
 *      -Ilibsystem_kernel/src tests/host/haptics_test.c libsystem_kernel/src/haptics.c \
 *      -o build/tests/host/haptics_test-plain
 *   clang -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
 *      -fno-sanitize-recover=all -DHAPTICS_HOST_TEST=1 \
 *      -Ilibsystem_kernel/src tests/host/haptics_test.c libsystem_kernel/src/haptics.c \
 *      -o build/tests/host/haptics_test-asan
 *
 * Covers:
 *   1. All feedback styles (Impact Light/Medium/Heavy/Soft/Rigid, Selection,
 *      Notification Success/Warning/Error, AudioServices 1519/1520/1521/4095,
 *      CoreHaptics transient intensity/sharpness mapping)
 *   2. Intensity clamping (NaN, -Inf, +Inf, -0.0, negatives, >1.0, subnormals)
 *   3. Versioned 32-byte wire encode/decode round-trip + malformed packet rejection
 *   4. Deterministic fuzz over random wire buffers
 *   5. Rate limiting (global 15 ms, selection 40 ms, 1 s sliding burst cap,
 *      backwards clock guard, non-consumption on rejected events)
 *   6. Host capability negotiation and explicit unsupported-effect fallbacks
 *   7. Disabled mode (env gating, kill switches, observe-only, host toggle,
 *      runtime toggle, sink errors, custom sink)
 *   8. End-to-end UIKit ObjC method swizzling (all 8 IMPs, ivar _style read,
 *      original IMP forwarding, 23G90 selectionChanged -> selectionChangedAtLocation:
 *      re-entrancy double-fire guard, missing runtime symbols)
 */
#define _GNU_SOURCE
#include <math.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "haptics.h"

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        g_failures++; \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

/* ------------------------------------------------------------------ */
/* Test clock, packet capture, env, and mock ObjC runtime              */
/* ------------------------------------------------------------------ */

static int64_t g_mock_now_ns = 0;

static const char *g_env_haptics = NULL;
static const char *g_env_no_haptics = NULL;
static const char *g_env_observe = NULL;
static const char *g_env_trace = NULL;

static char g_log_buf[8192];
static size_t g_log_len = 0;

#define MAX_PACKETS 128
static uint8_t g_pkts_raw[MAX_PACKETS][HAPTICS_WIRE_SIZE];
static haptics_event_t g_pkts_ev[MAX_PACKETS];
static int g_pkt_count = 0;
static int g_send_rc = 0;

/* Custom runtime sink capture */
static int g_custom_sink_count = 0;
static uint8_t g_custom_sink_last[HAPTICS_WIRE_SIZE];
static void *g_custom_sink_ctx_seen = NULL;

typedef haptics_point_t test_point_t;

typedef struct {
    uint64_t isa;
    uint8_t pad[0xa0];
    int64_t style; /* offset 0xa8, matching 23G90 UIImpactFeedbackGenerator._style */
} fake_impact_gen_t;

typedef struct {
    uint64_t isa;
    double last_time;
} fake_selection_gen_t;

typedef struct {
    uint64_t isa;
} fake_notification_gen_t;

static int g_cls_impact_tok;
static int g_cls_selection_tok;
static int g_cls_notification_tok;
static int g_ivar_style_tok;

static int g_sel_impact_tok;
static int g_sel_impact_intensity_tok;
static int g_sel_impact_loc_tok;
static int g_sel_impact_intensity_loc_tok;
static int g_sel_sel_tok;
static int g_sel_sel_loc_tok;
static int g_sel_notif_tok;
static int g_sel_notif_loc_tok;

static int g_meth_impact_tok;
static int g_meth_impact_intensity_tok;
static int g_meth_impact_loc_tok;
static int g_meth_impact_intensity_loc_tok;
static int g_meth_sel_tok;
static int g_meth_sel_loc_tok;
static int g_meth_notif_tok;
static int g_meth_notif_loc_tok;

static void *g_swizzled_impact = NULL;
static void *g_swizzled_impact_intensity = NULL;
static void *g_swizzled_impact_loc = NULL;
static void *g_swizzled_impact_intensity_loc = NULL;
static void *g_swizzled_sel = NULL;
static void *g_swizzled_sel_loc = NULL;
static void *g_swizzled_notif = NULL;
static void *g_swizzled_notif_loc = NULL;

static int g_orig_impact_calls = 0;
static int g_orig_impact_intensity_calls = 0;
static double g_orig_last_intensity = -1.0;
static int g_orig_impact_loc_calls = 0;
static int g_orig_impact_intensity_loc_calls = 0;
static int g_orig_sel_calls = 0;
static int g_orig_sel_loc_calls = 0;
static int g_orig_notif_calls = 0;
static int64_t g_orig_last_notif_type = -1;
static int g_orig_notif_loc_calls = 0;
static int g_sel_forwards_to_loc = 1; /* models real 23G90 tail-call */
static int g_provide_objc_syms = 1;
static int g_provide_uikit_classes = 1;
static int g_provide_style_ivar = 1;
static int g_dsc_uuid_matches = 0;
static int g_trigger_during_swizzle = 0;
static int g_sel_barrier_enabled = 0;
static pthread_mutex_t g_test_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_test_cv = PTHREAD_COND_INITIALIZER;
static int g_sel_entered_orig = 0;
static int g_sel_release_orig = 0;

static void orig_impact(void *self, void *cmd) {
    (void)self; (void)cmd;
    __atomic_add_fetch(&g_orig_impact_calls, 1, __ATOMIC_RELAXED);
}

static void orig_impact_intensity(void *self, void *cmd, double intensity) {
    (void)self; (void)cmd;
    g_orig_impact_intensity_calls++;
    g_orig_last_intensity = intensity;
}

static void orig_impact_loc(void *self, void *cmd, test_point_t pt) {
    (void)self; (void)cmd; (void)pt;
    g_orig_impact_loc_calls++;
}

static void orig_impact_intensity_loc(void *self, void *cmd,
                                      double intensity, test_point_t pt) {
    (void)self; (void)cmd; (void)pt;
    g_orig_impact_intensity_loc_calls++;
    g_orig_last_intensity = intensity;
}

static void orig_sel_loc(void *self, void *cmd, test_point_t pt) {
    (void)self; (void)cmd; (void)pt;
    __atomic_add_fetch(&g_orig_sel_loc_calls, 1, __ATOMIC_RELAXED);
}

static void orig_sel(void *self, void *cmd) {
    (void)cmd;
    pthread_mutex_lock(&g_test_lock);
    g_orig_sel_calls++;
    if (g_sel_barrier_enabled) {
        g_sel_entered_orig = 1;
        pthread_cond_broadcast(&g_test_cv);
        while (!g_sel_release_orig) {
            pthread_cond_wait(&g_test_cv, &g_test_lock);
        }
    }
    pthread_mutex_unlock(&g_test_lock);
    if (g_sel_forwards_to_loc && g_swizzled_sel_loc) {
        /* Models real 23G90 -[UISelectionFeedbackGenerator selectionChanged]
         * tail-calling objc_msgSend$selectionChangedAtLocation:. */
        void (*fn)(void *, void *, test_point_t) =
            (void (*)(void *, void *, test_point_t))g_swizzled_sel_loc;
        test_point_t null_pt = { 1e300, 1e300 };
        fn(self, &g_sel_sel_loc_tok, null_pt);
    }
}

static void orig_notif(void *self, void *cmd, int64_t type) {
    (void)self; (void)cmd;
    g_orig_notif_calls++;
    g_orig_last_notif_type = type;
}

static void orig_notif_loc(void *self, void *cmd, int64_t type, test_point_t pt) {
    (void)self; (void)cmd; (void)pt;
    g_orig_notif_loc_calls++;
    g_orig_last_notif_type = type;
}

static void *mock_objc_getClass(const char *name) {
    if (!g_provide_uikit_classes || !name) return NULL;
    if (strcmp(name, "UIImpactFeedbackGenerator") == 0) return &g_cls_impact_tok;
    if (strcmp(name, "UISelectionFeedbackGenerator") == 0) return &g_cls_selection_tok;
    if (strcmp(name, "UINotificationFeedbackGenerator") == 0) return &g_cls_notification_tok;
    return NULL;
}

static void *mock_sel_registerName(const char *name) {
    if (!name) return NULL;
    if (strcmp(name, "impactOccurred") == 0) return &g_sel_impact_tok;
    if (strcmp(name, "impactOccurredWithIntensity:") == 0) return &g_sel_impact_intensity_tok;
    if (strcmp(name, "impactOccurredAtLocation:") == 0) return &g_sel_impact_loc_tok;
    if (strcmp(name, "impactOccurredWithIntensity:atLocation:") == 0) return &g_sel_impact_intensity_loc_tok;
    if (strcmp(name, "selectionChanged") == 0) return &g_sel_sel_tok;
    if (strcmp(name, "selectionChangedAtLocation:") == 0) return &g_sel_sel_loc_tok;
    if (strcmp(name, "notificationOccurred:") == 0) return &g_sel_notif_tok;
    if (strcmp(name, "notificationOccurred:atLocation:") == 0) return &g_sel_notif_loc_tok;
    return NULL;
}

static void *mock_class_getInstanceMethod(void *cls, void *sel) {
    if (cls == &g_cls_impact_tok) {
        if (sel == &g_sel_impact_tok) return &g_meth_impact_tok;
        if (sel == &g_sel_impact_intensity_tok) return &g_meth_impact_intensity_tok;
        if (sel == &g_sel_impact_loc_tok) return &g_meth_impact_loc_tok;
        if (sel == &g_sel_impact_intensity_loc_tok) return &g_meth_impact_intensity_loc_tok;
    } else if (cls == &g_cls_selection_tok) {
        if (sel == &g_sel_sel_tok) return &g_meth_sel_tok;
        if (sel == &g_sel_sel_loc_tok) return &g_meth_sel_loc_tok;
    } else if (cls == &g_cls_notification_tok) {
        if (sel == &g_sel_notif_tok) return &g_meth_notif_tok;
        if (sel == &g_sel_notif_loc_tok) return &g_meth_notif_loc_tok;
    }
    return NULL;
}

static void *mock_method_getImplementation(void *m) {
    if (m == &g_meth_impact_tok) return (void *)orig_impact;
    if (m == &g_meth_impact_intensity_tok) return (void *)orig_impact_intensity;
    if (m == &g_meth_impact_loc_tok) return (void *)orig_impact_loc;
    if (m == &g_meth_impact_intensity_loc_tok) return (void *)orig_impact_intensity_loc;
    if (m == &g_meth_sel_tok) return (void *)orig_sel;
    if (m == &g_meth_sel_loc_tok) return (void *)orig_sel_loc;
    if (m == &g_meth_notif_tok) return (void *)orig_notif;
    if (m == &g_meth_notif_loc_tok) return (void *)orig_notif_loc;
    return NULL;
}

static void *mock_method_setImplementation(void *m, void *imp) {
    if (g_trigger_during_swizzle && m == &g_meth_impact_tok) {
        /* Prove haptics_install_hooks() does NOT hold g_lock during swizzling:
         * calling haptics_trigger() re-entrantly here must never deadlock! */
        g_trigger_during_swizzle = 0;
        CHECK(haptics_trigger_selection() == HAPTICS_STATUS_OK);
    }
    if (m == &g_meth_impact_tok) { g_swizzled_impact = imp; return (void *)orig_impact; }
    if (m == &g_meth_impact_intensity_tok) { g_swizzled_impact_intensity = imp; return (void *)orig_impact_intensity; }
    if (m == &g_meth_impact_loc_tok) { g_swizzled_impact_loc = imp; return (void *)orig_impact_loc; }
    if (m == &g_meth_impact_intensity_loc_tok) { g_swizzled_impact_intensity_loc = imp; return (void *)orig_impact_intensity_loc; }
    if (m == &g_meth_sel_tok) { g_swizzled_sel = imp; return (void *)orig_sel; }
    if (m == &g_meth_sel_loc_tok) { g_swizzled_sel_loc = imp; return (void *)orig_sel_loc; }
    if (m == &g_meth_notif_tok) { g_swizzled_notif = imp; return (void *)orig_notif; }
    if (m == &g_meth_notif_loc_tok) { g_swizzled_notif_loc = imp; return (void *)orig_notif_loc; }
    return NULL;
}

static void *mock_class_getInstanceVariable(void *cls, const char *name) {
    if (g_provide_style_ivar && cls == &g_cls_impact_tok &&
        name && strcmp(name, "_style") == 0) {
        return &g_ivar_style_tok;
    }
    return NULL;
}

static intptr_t mock_ivar_getOffset(void *ivar) {
    if (ivar == &g_ivar_style_tok) {
        return (intptr_t)offsetof(fake_impact_gen_t, style);
    }
    return -1;
}

static void *mock_dlsym(const char *name) {
    if (!g_provide_objc_syms || !name) return NULL;
    if (strcmp(name, "objc_getClass") == 0) return (void *)mock_objc_getClass;
    if (strcmp(name, "sel_registerName") == 0) return (void *)mock_sel_registerName;
    if (strcmp(name, "class_getInstanceMethod") == 0) return (void *)mock_class_getInstanceMethod;
    if (strcmp(name, "method_getImplementation") == 0) return (void *)mock_method_getImplementation;
    if (strcmp(name, "method_setImplementation") == 0) return (void *)mock_method_setImplementation;
    if (strcmp(name, "class_getInstanceVariable") == 0) return (void *)mock_class_getInstanceVariable;
    if (strcmp(name, "ivar_getOffset") == 0) return (void *)mock_ivar_getOffset;
    return NULL;
}

static const char *mock_getenv(const char *name) {
    if (!name) return NULL;
    if (strcmp(name, "IOSWINE_HAPTICS") == 0) return g_env_haptics;
    if (strcmp(name, "IOSWINE_NO_HAPTICS") == 0) return g_env_no_haptics;
    if (strcmp(name, "IOSWINE_HAPTICS_OBSERVE") == 0) return g_env_observe;
    if (strcmp(name, "IOSWINE_HAPTICS_TRACE") == 0) return g_env_trace;
    return NULL;
}

static int64_t mock_now_ns(void) {
    return g_mock_now_ns;
}

static int mock_send_packet(const uint8_t *wire_buf, size_t wire_len,
                            const haptics_event_t *ev) {
    int rc;
    pthread_mutex_lock(&g_test_lock);
    rc = g_send_rc;
    if (rc == 0 && wire_len == HAPTICS_WIRE_SIZE && g_pkt_count < MAX_PACKETS) {
        memcpy(g_pkts_raw[g_pkt_count], wire_buf, HAPTICS_WIRE_SIZE);
        g_pkts_ev[g_pkt_count] = *ev;
        g_pkt_count++;
    }
    pthread_mutex_unlock(&g_test_lock);
    return rc;
}

static void mock_log(const char *msg, size_t len) {
    pthread_mutex_lock(&g_test_lock);
    size_t n = len;
    if (g_log_len + n >= sizeof(g_log_buf)) {
        n = sizeof(g_log_buf) - 1u - g_log_len;
    }
    memcpy(g_log_buf + g_log_len, msg, n);
    g_log_len += n;
    g_log_buf[g_log_len] = '\0';
    pthread_mutex_unlock(&g_test_lock);
}

static uint64_t mock_tid(void) {
    return (uint64_t)(uintptr_t)pthread_self();
}

static int mock_dsc_uuid_matches(void) {
    return g_dsc_uuid_matches;
}

static int custom_sink_cb(const uint8_t *wire_buf, size_t wire_len,
                          const haptics_event_t *ev, void *ctx) {
    (void)ev;
    if (wire_len != HAPTICS_WIRE_SIZE) return -1;
    memcpy(g_custom_sink_last, wire_buf, HAPTICS_WIRE_SIZE);
    g_custom_sink_ctx_seen = ctx;
    g_custom_sink_count++;
    return 0;
}

static const haptics_test_ops_t g_ops = {
    .dlsym_fn = mock_dlsym,
    .getenv_fn = mock_getenv,
    .now_ns_fn = mock_now_ns,
    .send_packet_fn = mock_send_packet,
    .log_fn = mock_log,
    .tid_fn = mock_tid,
    .dsc_uuid_matches_23g90_fn = mock_dsc_uuid_matches,
};

static const haptics_test_ops_t g_ops_no_transport = {
    .dlsym_fn = mock_dlsym,
    .getenv_fn = mock_getenv,
    .now_ns_fn = mock_now_ns,
    .send_packet_fn = NULL,
    .log_fn = mock_log,
    .tid_fn = mock_tid,
    .dsc_uuid_matches_23g90_fn = mock_dsc_uuid_matches,
};

static void reset_fixture(void) {
    g_mock_now_ns = 1000000000LL; /* start at 1 s */
    g_env_haptics = "1";
    g_env_no_haptics = NULL;
    g_env_observe = NULL;
    g_env_trace = "1";
    g_log_len = 0;
    g_log_buf[0] = '\0';
    g_pkt_count = 0;
    g_send_rc = 0;
    g_custom_sink_count = 0;
    g_custom_sink_ctx_seen = NULL;
    memset(g_custom_sink_last, 0, sizeof(g_custom_sink_last));
    g_swizzled_impact = NULL;
    g_swizzled_impact_intensity = NULL;
    g_swizzled_impact_loc = NULL;
    g_swizzled_impact_intensity_loc = NULL;
    g_swizzled_sel = NULL;
    g_swizzled_sel_loc = NULL;
    g_swizzled_notif = NULL;
    g_swizzled_notif_loc = NULL;
    g_orig_impact_calls = 0;
    g_orig_impact_intensity_calls = 0;
    g_orig_last_intensity = -1.0;
    g_orig_impact_loc_calls = 0;
    g_orig_impact_intensity_loc_calls = 0;
    g_orig_sel_calls = 0;
    g_orig_sel_loc_calls = 0;
    g_orig_notif_calls = 0;
    g_orig_last_notif_type = -1;
    g_orig_notif_loc_calls = 0;
    g_sel_forwards_to_loc = 1;
    g_provide_objc_syms = 1;
    g_provide_uikit_classes = 1;
    g_provide_style_ivar = 1;
    g_dsc_uuid_matches = 0;
    g_trigger_during_swizzle = 0;
    g_sel_barrier_enabled = 0;
    g_sel_entered_orig = 0;
    g_sel_release_orig = 0;
    haptics_test_reset();
    haptics_test_configure(&g_ops);
}

static uint32_t f32_bits(float f) {
    uint32_t u = 0;
    memcpy(&u, &f, sizeof(u));
    return u;
}

static float bits_f32(uint32_t u) {
    float f = 0.0f;
    memcpy(&f, &u, sizeof(f));
    return f;
}

/* ------------------------------------------------------------------ */
/* 1. Feedback styles & mappings                                       */
/* ------------------------------------------------------------------ */

static void test_all_feedback_styles(void) {
    haptics_stats_t st;
    reset_fixture();
    haptics_set_rate_limit(0, 0, 0);

    /* Impact styles 0..4 */
    CHECK(haptics_from_ui_impact_style(HAPTICS_UI_IMPACT_LIGHT) == HAPTICS_EFFECT_IMPACT_LIGHT);
    CHECK(haptics_from_ui_impact_style(HAPTICS_UI_IMPACT_MEDIUM) == HAPTICS_EFFECT_IMPACT_MEDIUM);
    CHECK(haptics_from_ui_impact_style(HAPTICS_UI_IMPACT_HEAVY) == HAPTICS_EFFECT_IMPACT_HEAVY);
    CHECK(haptics_from_ui_impact_style(HAPTICS_UI_IMPACT_SOFT) == HAPTICS_EFFECT_IMPACT_SOFT);
    CHECK(haptics_from_ui_impact_style(HAPTICS_UI_IMPACT_RIGID) == HAPTICS_EFFECT_IMPACT_RIGID);
    CHECK(haptics_from_ui_impact_style(-1) == HAPTICS_EFFECT_NONE);
    CHECK(haptics_from_ui_impact_style(5) == HAPTICS_EFFECT_NONE);

    for (int64_t s = 0; s <= 4; s++) {
        CHECK(haptics_trigger_impact(s, 0.2 * (double)(s + 1)) == HAPTICS_STATUS_OK);
    }
    CHECK(g_pkt_count == 5);
    CHECK(g_pkts_ev[0].effect == HAPTICS_EFFECT_IMPACT_LIGHT);
    CHECK(g_pkts_ev[1].effect == HAPTICS_EFFECT_IMPACT_MEDIUM);
    CHECK(g_pkts_ev[2].effect == HAPTICS_EFFECT_IMPACT_HEAVY);
    CHECK(g_pkts_ev[3].effect == HAPTICS_EFFECT_IMPACT_SOFT);
    CHECK(g_pkts_ev[4].effect == HAPTICS_EFFECT_IMPACT_RIGID);
    for (int i = 0; i < 5; i++) {
        CHECK(g_pkts_ev[i].source == HAPTICS_SOURCE_IMPACT);
        CHECK(g_pkts_ev[i].requested_effect == g_pkts_ev[i].effect);
        CHECK((g_pkts_ev[i].flags & HAPTICS_FLAG_RESPECT_SYSTEM_SETTINGS) != 0);
        CHECK((g_pkts_ev[i].flags & HAPTICS_FLAG_FALLBACK) == 0);
        CHECK(g_pkts_ev[i].duration_ms == haptics_default_duration_ms((haptics_effect_t)g_pkts_ev[i].effect));
        CHECK(g_pkts_ev[i].duration_ms > 0u);
    }

    /* Selection */
    CHECK(haptics_trigger_selection() == HAPTICS_STATUS_OK);
    CHECK(g_pkt_count == 6);
    CHECK(g_pkts_ev[5].effect == HAPTICS_EFFECT_SELECTION);
    CHECK(g_pkts_ev[5].source == HAPTICS_SOURCE_SELECTION);
    CHECK(g_pkts_ev[5].intensity == 1.0f);

    /* Notification types 0..2 */
    CHECK(haptics_from_ui_notification_type(HAPTICS_UI_NOTIFY_SUCCESS) == HAPTICS_EFFECT_NOTIFY_SUCCESS);
    CHECK(haptics_from_ui_notification_type(HAPTICS_UI_NOTIFY_WARNING) == HAPTICS_EFFECT_NOTIFY_WARNING);
    CHECK(haptics_from_ui_notification_type(HAPTICS_UI_NOTIFY_ERROR) == HAPTICS_EFFECT_NOTIFY_ERROR);
    CHECK(haptics_from_ui_notification_type(-1) == HAPTICS_EFFECT_NONE);
    CHECK(haptics_from_ui_notification_type(3) == HAPTICS_EFFECT_NONE);

    CHECK(haptics_trigger_notification(HAPTICS_UI_NOTIFY_SUCCESS) == HAPTICS_STATUS_OK);
    CHECK(haptics_trigger_notification(HAPTICS_UI_NOTIFY_WARNING) == HAPTICS_STATUS_OK);
    CHECK(haptics_trigger_notification(HAPTICS_UI_NOTIFY_ERROR) == HAPTICS_STATUS_OK);
    CHECK(g_pkt_count == 9);
    CHECK(g_pkts_ev[6].effect == HAPTICS_EFFECT_NOTIFY_SUCCESS);
    CHECK(g_pkts_ev[7].effect == HAPTICS_EFFECT_NOTIFY_WARNING);
    CHECK(g_pkts_ev[8].effect == HAPTICS_EFFECT_NOTIFY_ERROR);
    CHECK(g_pkts_ev[6].source == HAPTICS_SOURCE_NOTIFICATION);

    /* Legacy AudioServices system sounds */
    CHECK(haptics_trigger_system_sound(HAPTICS_SSID_PEEK) == HAPTICS_STATUS_OK);
    CHECK(haptics_trigger_system_sound(HAPTICS_SSID_POP) == HAPTICS_STATUS_OK);
    CHECK(haptics_trigger_system_sound(HAPTICS_SSID_NOPE) == HAPTICS_STATUS_OK);
    CHECK(haptics_trigger_system_sound(HAPTICS_SSID_VIBRATE) == HAPTICS_STATUS_OK);
    CHECK(g_pkt_count == 13);
    CHECK(g_pkts_ev[9].effect == HAPTICS_EFFECT_LEGACY_PEEK);
    CHECK(g_pkts_ev[10].effect == HAPTICS_EFFECT_LEGACY_POP);
    CHECK(g_pkts_ev[11].effect == HAPTICS_EFFECT_LEGACY_NOPE);
    CHECK(g_pkts_ev[12].effect == HAPTICS_EFFECT_LEGACY_VIBRATE);
    CHECK((g_pkts_ev[9].flags & HAPTICS_FLAG_FROM_SYSTEM_SOUND) != 0);
    CHECK(g_pkts_ev[12].duration_ms == 400u);

    /* Non-haptic AudioServices sound IDs rejected cleanly */
    CHECK(haptics_trigger_system_sound(0u) == HAPTICS_STATUS_INVALID);
    CHECK(haptics_trigger_system_sound(1000u) == HAPTICS_STATUS_INVALID);
    CHECK(haptics_trigger_system_sound(1104u) == HAPTICS_STATUS_INVALID);

    /* CoreHaptics transient mapping */
    CHECK(haptics_trigger_corehaptics_transient(0.5, 0.1) == HAPTICS_STATUS_OK);
    CHECK(g_pkts_ev[g_pkt_count - 1].effect == HAPTICS_EFFECT_IMPACT_SOFT);
    CHECK(g_pkts_ev[g_pkt_count - 1].source == HAPTICS_SOURCE_CORE_HAPTICS);

    CHECK(haptics_trigger_corehaptics_transient(0.8, 0.9) == HAPTICS_STATUS_OK);
    CHECK(g_pkts_ev[g_pkt_count - 1].effect == HAPTICS_EFFECT_IMPACT_RIGID);

    CHECK(haptics_trigger_corehaptics_transient(0.2, 0.5) == HAPTICS_STATUS_OK);
    CHECK(g_pkts_ev[g_pkt_count - 1].effect == HAPTICS_EFFECT_IMPACT_LIGHT);

    CHECK(haptics_trigger_corehaptics_transient(0.55, 0.5) == HAPTICS_STATUS_OK);
    CHECK(g_pkts_ev[g_pkt_count - 1].effect == HAPTICS_EFFECT_IMPACT_MEDIUM);

    CHECK(haptics_trigger_corehaptics_transient(0.95, 0.5) == HAPTICS_STATUS_OK);
    CHECK(g_pkts_ev[g_pkt_count - 1].effect == HAPTICS_EFFECT_IMPACT_HEAVY);

    /* Names & invalid durations */
    CHECK(strcmp(haptics_effect_name(HAPTICS_EFFECT_IMPACT_RIGID), "impact_rigid") == 0);
    CHECK(strcmp(haptics_effect_name(HAPTICS_EFFECT_NONE), "none") == 0);
    CHECK(strcmp(haptics_effect_name((haptics_effect_t)99), "none") == 0);
    CHECK(haptics_default_duration_ms(HAPTICS_EFFECT_NONE) == 0u);
    CHECK(haptics_default_duration_ms((haptics_effect_t)99) == 0u);

    haptics_get_stats(&st);
    CHECK(st.emitted_count == 18u);
    CHECK(st.invalid_count == 3u);
    CHECK(st.fallback_count == 0u);
}

/* ------------------------------------------------------------------ */
/* 2. Intensity clamping                                               */
/* ------------------------------------------------------------------ */

static void test_intensity_clamping(void) {
    double pos_inf = INFINITY;
    double neg_inf = -INFINITY;
    double qnan = NAN;
    double neg_zero = -0.0;
    haptics_event_t ev;

    CHECK(f32_bits(haptics_clamp_intensity(0.0)) == 0x00000000u);
    CHECK(f32_bits(haptics_clamp_intensity(neg_zero)) == 0x00000000u);
    CHECK(f32_bits(haptics_clamp_intensity(-0.001)) == 0x00000000u);
    CHECK(f32_bits(haptics_clamp_intensity(-1e9)) == 0x00000000u);
    CHECK(f32_bits(haptics_clamp_intensity(neg_inf)) == 0x00000000u);
    CHECK(f32_bits(haptics_clamp_intensity(qnan)) == 0x00000000u);
    CHECK(f32_bits(haptics_clamp_intensity(-qnan)) == 0x00000000u);
    CHECK(f32_bits(haptics_clamp_intensity(1e-300)) == 0x00000000u);

    CHECK(f32_bits(haptics_clamp_intensity(1.0)) == 0x3f800000u);
    CHECK(f32_bits(haptics_clamp_intensity(1.0001)) == 0x3f800000u);
    CHECK(f32_bits(haptics_clamp_intensity(1e9)) == 0x3f800000u);
    CHECK(f32_bits(haptics_clamp_intensity(pos_inf)) == 0x3f800000u);
    CHECK(f32_bits(haptics_clamp_intensity(1.0 - 1e-12)) == 0x3f800000u);

    CHECK(haptics_clamp_intensity(0.5) == 0.5f);
    CHECK(haptics_clamp_intensity(0.25) == 0.25f);
    CHECK(haptics_clamp_intensity(0.75) == 0.75f);

    /* Verify clamping end-to-end through haptics_trigger */
    reset_fixture();
    haptics_set_rate_limit(0, 0, 0);
    CHECK(haptics_trigger(HAPTICS_EFFECT_IMPACT_MEDIUM, qnan,
                          HAPTICS_SOURCE_IMPACT, 0u, &ev) == HAPTICS_STATUS_OK);
    CHECK(f32_bits(ev.intensity) == 0x00000000u);

    CHECK(haptics_trigger(HAPTICS_EFFECT_IMPACT_MEDIUM, -42.0,
                          HAPTICS_SOURCE_IMPACT, 0u, &ev) == HAPTICS_STATUS_OK);
    CHECK(f32_bits(ev.intensity) == 0x00000000u);

    CHECK(haptics_trigger(HAPTICS_EFFECT_IMPACT_MEDIUM, 99.5,
                          HAPTICS_SOURCE_IMPACT, 0u, &ev) == HAPTICS_STATUS_OK);
    CHECK(f32_bits(ev.intensity) == 0x3f800000u);

    CHECK(haptics_trigger(HAPTICS_EFFECT_IMPACT_MEDIUM, 0.375,
                          HAPTICS_SOURCE_IMPACT, 0u, &ev) == HAPTICS_STATUS_OK);
    CHECK(ev.intensity == 0.375f);
}

/* ------------------------------------------------------------------ */
/* 3. Wire encode/decode round-trip and malformed packet rejection     */
/* ------------------------------------------------------------------ */

static void test_wire_codec(void) {
    uint8_t buf[64];
    haptics_event_t in, out;
    size_t n;

    /* Direct effect round-trip for every effect 1..13 */
    for (uint32_t eff = 1u; eff <= HAPTICS_EFFECT_MAX; eff++) {
        memset(&in, 0, sizeof(in));
        memset(&out, 0xaa, sizeof(out));
        in.magic = HAPTICS_WIRE_MAGIC;
        in.version = HAPTICS_WIRE_VERSION;
        in.flags = HAPTICS_FLAG_RESPECT_SYSTEM_SETTINGS;
        in.effect = (uint8_t)eff;
        in.requested_effect = (uint8_t)eff;
        in.source = (uint8_t)((eff % HAPTICS_SOURCE_MAX) + 1u);
        if (in.source == HAPTICS_SOURCE_SYSTEM_SOUND) {
            in.flags |= HAPTICS_FLAG_FROM_SYSTEM_SOUND;
        }
        in.reserved = 0u;
        in.intensity = (eff == 1u) ? 0.0f : ((eff == HAPTICS_EFFECT_MAX) ? 1.0f : 0.625f);
        in.duration_ms = haptics_default_duration_ms((haptics_effect_t)eff);
        in.seq = 100u + eff;
        in.timestamp_ns = 1234567890123LL + (int64_t)eff;

        n = haptics_encode_event(buf, sizeof(buf), &in);
        CHECK(n == HAPTICS_WIRE_SIZE);
        /* Cross-check exact little-endian ASCII "HPTC" bytes (0x43545048). */
        CHECK(HAPTICS_WIRE_MAGIC == 0x43545048u);
        CHECK(buf[0] == 'H' && buf[1] == 'P' && buf[2] == 'T' && buf[3] == 'C');
        CHECK(buf[0] == 0x48u && buf[1] == 0x50u && buf[2] == 0x54u && buf[3] == 0x43u);
        CHECK(memcmp(buf, "HPTC", 4) == 0);
        CHECK(buf[4] == 1u && buf[5] == 0u);

        CHECK(haptics_decode_event(buf, n, &out) == HAPTICS_WIRE_OK);
        CHECK(out.magic == in.magic);
        CHECK(out.version == in.version);
        CHECK(out.flags == in.flags);
        CHECK(out.effect == in.effect);
        CHECK(out.requested_effect == in.requested_effect);
        CHECK(out.source == in.source);
        CHECK(out.reserved == 0u);
        CHECK(f32_bits(out.intensity) == f32_bits(in.intensity));
        CHECK(out.duration_ms == in.duration_ms);
        CHECK(out.seq == in.seq);
        CHECK(out.timestamp_ns == in.timestamp_ns);
    }

    /* Fallback packet round-trip */
    memset(&in, 0, sizeof(in));
    in.magic = HAPTICS_WIRE_MAGIC;
    in.version = HAPTICS_WIRE_VERSION;
    in.flags = HAPTICS_FLAG_FALLBACK | HAPTICS_FLAG_RESPECT_SYSTEM_SETTINGS;
    in.effect = HAPTICS_EFFECT_IMPACT_HEAVY;
    in.requested_effect = HAPTICS_EFFECT_IMPACT_RIGID;
    in.source = HAPTICS_SOURCE_IMPACT;
    in.reserved = 0u;
    in.intensity = 0.875f;
    in.duration_ms = 30u;
    in.seq = 7u;
    in.timestamp_ns = 0LL;
    CHECK(haptics_encode_event(buf, sizeof(buf), &in) == HAPTICS_WIRE_SIZE);
    CHECK(haptics_decode_event(buf, HAPTICS_WIRE_SIZE, &out) == HAPTICS_WIRE_OK);
    CHECK(out.effect == HAPTICS_EFFECT_IMPACT_HEAVY);
    CHECK(out.requested_effect == HAPTICS_EFFECT_IMPACT_RIGID);
    CHECK((out.flags & HAPTICS_FLAG_FALLBACK) != 0);

    /* Encode rejections */
    CHECK(haptics_encode_event(NULL, sizeof(buf), &in) == 0);
    CHECK(haptics_encode_event(buf, sizeof(buf), NULL) == 0);
    CHECK(haptics_encode_event(buf, HAPTICS_WIRE_SIZE - 1u, &in) == 0);

    /* Decode rejections for every malformed field */
    CHECK(haptics_decode_event(NULL, HAPTICS_WIRE_SIZE, &out) == HAPTICS_WIRE_ERR_ARGS);
    CHECK(haptics_decode_event(buf, HAPTICS_WIRE_SIZE, NULL) == HAPTICS_WIRE_ERR_ARGS);
    CHECK(haptics_decode_event(buf, 0u, &out) == HAPTICS_WIRE_ERR_LENGTH);
    CHECK(haptics_decode_event(buf, HAPTICS_WIRE_SIZE - 1u, &out) == HAPTICS_WIRE_ERR_LENGTH);
    CHECK(haptics_decode_event(buf, HAPTICS_WIRE_SIZE + 1u, &out) == HAPTICS_WIRE_ERR_LENGTH);

    {
        uint8_t bad[HAPTICS_WIRE_SIZE];
        /* Bad magic */
        memcpy(bad, buf, HAPTICS_WIRE_SIZE);
        bad[0] ^= 0xffu;
        CHECK(haptics_decode_event(bad, HAPTICS_WIRE_SIZE, &out) == HAPTICS_WIRE_ERR_MAGIC);

        /* Bad version (0 and 2) */
        memcpy(bad, buf, HAPTICS_WIRE_SIZE);
        bad[4] = 0u;
        CHECK(haptics_decode_event(bad, HAPTICS_WIRE_SIZE, &out) == HAPTICS_WIRE_ERR_VERSION);
        bad[4] = 2u;
        CHECK(haptics_decode_event(bad, HAPTICS_WIRE_SIZE, &out) == HAPTICS_WIRE_ERR_VERSION);

        /* Unknown flag bits */
        memcpy(bad, buf, HAPTICS_WIRE_SIZE);
        bad[6] |= 0x08u;
        CHECK(haptics_decode_event(bad, HAPTICS_WIRE_SIZE, &out) == HAPTICS_WIRE_ERR_FLAGS);
        bad[6] = 0u;
        bad[7] = 0x80u;
        CHECK(haptics_decode_event(bad, HAPTICS_WIRE_SIZE, &out) == HAPTICS_WIRE_ERR_FLAGS);

        /* Strict flags: missing RESPECT_SYSTEM_SETTINGS rejected */
        memcpy(bad, buf, HAPTICS_WIRE_SIZE);
        bad[6] &= (uint8_t)(~HAPTICS_FLAG_RESPECT_SYSTEM_SETTINGS);
        CHECK(haptics_decode_event(bad, HAPTICS_WIRE_SIZE, &out) == HAPTICS_WIRE_ERR_FLAGS);

        /* Strict flags: FROM_SYSTEM_SOUND mismatched with source rejected */
        memcpy(bad, buf, HAPTICS_WIRE_SIZE);
        bad[6] |= (uint8_t)HAPTICS_FLAG_FROM_SYSTEM_SOUND; /* source is IMPACT */
        CHECK(haptics_decode_event(bad, HAPTICS_WIRE_SIZE, &out) == HAPTICS_WIRE_ERR_FLAGS);
        memcpy(bad, buf, HAPTICS_WIRE_SIZE);
        bad[10] = HAPTICS_SOURCE_SYSTEM_SOUND; /* missing FROM_SYSTEM_SOUND */
        CHECK(haptics_decode_event(bad, HAPTICS_WIRE_SIZE, &out) == HAPTICS_WIRE_ERR_FLAGS);

        /* Non-zero reserved byte */
        memcpy(bad, buf, HAPTICS_WIRE_SIZE);
        bad[11] = 1u;
        CHECK(haptics_decode_event(bad, HAPTICS_WIRE_SIZE, &out) == HAPTICS_WIRE_ERR_RESERVED);

        /* Out-of-range effect / requested_effect */
        memcpy(bad, buf, HAPTICS_WIRE_SIZE);
        bad[8] = 0u;
        CHECK(haptics_decode_event(bad, HAPTICS_WIRE_SIZE, &out) == HAPTICS_WIRE_ERR_EFFECT);
        bad[8] = HAPTICS_EFFECT_MAX + 1u;
        CHECK(haptics_decode_event(bad, HAPTICS_WIRE_SIZE, &out) == HAPTICS_WIRE_ERR_EFFECT);
        memcpy(bad, buf, HAPTICS_WIRE_SIZE);
        bad[9] = 0u;
        CHECK(haptics_decode_event(bad, HAPTICS_WIRE_SIZE, &out) == HAPTICS_WIRE_ERR_EFFECT);

        /* Inconsistent FALLBACK flag: set when effect == requested_effect */
        memcpy(bad, buf, HAPTICS_WIRE_SIZE);
        bad[9] = bad[8];
        CHECK(haptics_decode_event(bad, HAPTICS_WIRE_SIZE, &out) == HAPTICS_WIRE_ERR_EFFECT);

        /* Inconsistent FALLBACK flag: clear when effect != requested_effect */
        memcpy(bad, buf, HAPTICS_WIRE_SIZE);
        bad[6] &= (uint8_t)(~HAPTICS_FLAG_FALLBACK);
        CHECK(haptics_decode_event(bad, HAPTICS_WIRE_SIZE, &out) == HAPTICS_WIRE_ERR_EFFECT);

        /* Bad source */
        memcpy(bad, buf, HAPTICS_WIRE_SIZE);
        bad[10] = 0u;
        CHECK(haptics_decode_event(bad, HAPTICS_WIRE_SIZE, &out) == HAPTICS_WIRE_ERR_SOURCE);
        bad[10] = HAPTICS_SOURCE_MAX + 1u;
        CHECK(haptics_decode_event(bad, HAPTICS_WIRE_SIZE, &out) == HAPTICS_WIRE_ERR_SOURCE);

        /* Bad intensity encodings: -0.0f, -0.5f, 1.5f, +Inf, -Inf, qNaN, sNaN */
        {
            const uint32_t bad_floats[] = {
                0x80000000u, /* -0.0f */
                0xbf000000u, /* -0.5f */
                0x3f800001u, /* nextafter(1.0f, +inf) */
                0x3fc00000u, /* 1.5f */
                0x7f800000u, /* +Inf */
                0xff800000u, /* -Inf */
                0x7fc00000u, /* qNaN */
                0x7f800001u, /* sNaN */
            };
            for (size_t i = 0; i < sizeof(bad_floats) / sizeof(bad_floats[0]); i++) {
                uint32_t u = bad_floats[i];
                memcpy(bad, buf, HAPTICS_WIRE_SIZE);
                bad[12] = (uint8_t)(u & 0xffu);
                bad[13] = (uint8_t)((u >> 8) & 0xffu);
                bad[14] = (uint8_t)((u >> 16) & 0xffu);
                bad[15] = (uint8_t)((u >> 24) & 0xffu);
                CHECK(haptics_decode_event(bad, HAPTICS_WIRE_SIZE, &out) == HAPTICS_WIRE_ERR_INTENSITY);
                /* Also verify encoder refuses the same float */
                {
                    haptics_event_t ev_bad = in;
                    ev_bad.intensity = bits_f32(u);
                    CHECK(haptics_encode_event(buf, sizeof(buf), &ev_bad) == 0);
                }
            }
        }

        /* Bad duration (> HAPTICS_MAX_DURATION_MS) */
        memcpy(bad, buf, HAPTICS_WIRE_SIZE);
        bad[16] = (uint8_t)((HAPTICS_MAX_DURATION_MS + 1u) & 0xffu);
        bad[17] = (uint8_t)(((HAPTICS_MAX_DURATION_MS + 1u) >> 8) & 0xffu);
        bad[18] = 0u;
        bad[19] = 0u;
        CHECK(haptics_decode_event(bad, HAPTICS_WIRE_SIZE, &out) == HAPTICS_WIRE_ERR_DURATION);

        /* Negative timestamp_ns */
        memcpy(bad, buf, HAPTICS_WIRE_SIZE);
        for (int i = 24; i < 32; i++) bad[i] = 0xffu; /* -1 */
        CHECK(haptics_decode_event(bad, HAPTICS_WIRE_SIZE, &out) == HAPTICS_WIRE_ERR_TIMESTAMP);
    }
}

/* ------------------------------------------------------------------ */
/* 4. Deterministic fuzz over wire decoder                             */
/* ------------------------------------------------------------------ */

static uint32_t g_rng = 0x51a7f00du;
static uint32_t rng_next(void) {
    g_rng = g_rng * 1664525u + 1013904223u;
    return g_rng;
}

static void test_wire_fuzz(void) {
    uint8_t raw[HAPTICS_WIRE_SIZE];
    uint8_t reenc[HAPTICS_WIRE_SIZE];
    haptics_event_t ev;
    int accepted = 0;
    int rejected = 0;

    for (int i = 0; i < 5000; i++) {
        for (size_t j = 0; j < sizeof(raw); j++) {
            raw[j] = (uint8_t)(rng_next() & 0xffu);
        }
        /* Half the time stamp a valid LE "HPTC" magic + version to reach deeper checks. */
        if ((i & 1) != 0) {
            raw[0] = 'H'; raw[1] = 'P'; raw[2] = 'T'; raw[3] = 'C';
            raw[4] = 1u; raw[5] = 0u;
        }
        if (haptics_decode_event(raw, sizeof(raw), &ev) == HAPTICS_WIRE_OK) {
            accepted++;
            CHECK(haptics_encode_event(reenc, sizeof(reenc), &ev) == HAPTICS_WIRE_SIZE);
            CHECK(memcmp(raw, reenc, HAPTICS_WIRE_SIZE) == 0);
        } else {
            rejected++;
        }
    }
    CHECK(rejected > 4500);
    CHECK(accepted >= 0);
}

/* ------------------------------------------------------------------ */
/* 5. Rate limiting                                                    */
/* ------------------------------------------------------------------ */

static void test_rate_limiting(void) {
    haptics_stats_t st;

    /* 5a. Global 15 ms interval + selection 40 ms interval + timestamp=0 start */
    reset_fixture();
    g_mock_now_ns = 0LL; /* verify t=0 works cleanly on first event */
    CHECK(haptics_trigger_selection() == HAPTICS_STATUS_OK);
    CHECK(g_pkt_count == 1);

    /* Within 15 ms global interval: both impact and selection blocked */
    g_mock_now_ns = 14999999LL;
    CHECK(haptics_trigger_impact(HAPTICS_UI_IMPACT_LIGHT, 1.0) == HAPTICS_STATUS_RATE_LIMITED);
    CHECK(haptics_trigger_selection() == HAPTICS_STATUS_RATE_LIMITED);
    CHECK(g_pkt_count == 1);

    /* At 15 ms: impact allowed, selection still blocked until 40 ms */
    g_mock_now_ns = 15000000LL;
    CHECK(haptics_trigger_impact(HAPTICS_UI_IMPACT_LIGHT, 1.0) == HAPTICS_STATUS_OK);
    CHECK(g_pkt_count == 2);

    g_mock_now_ns = 39999999LL;
    CHECK(haptics_trigger_selection() == HAPTICS_STATUS_RATE_LIMITED);
    CHECK(g_pkt_count == 2);

    /* At 40 ms: selection allowed (global 15 ms also satisfied since last impact at 15 ms) */
    g_mock_now_ns = 40000000LL;
    CHECK(haptics_trigger_selection() == HAPTICS_STATUS_OK);
    CHECK(g_pkt_count == 3);

    /* Backwards clock jump safely rate-limited without underflow/UB */
    g_mock_now_ns = 10000000LL;
    CHECK(haptics_trigger_impact(HAPTICS_UI_IMPACT_MEDIUM, 1.0) == HAPTICS_STATUS_RATE_LIMITED);
    CHECK(g_pkt_count == 3);

    /* Sequence numbers stayed contiguous despite rate-limited drops */
    CHECK(g_pkts_ev[0].seq == 1u);
    CHECK(g_pkts_ev[1].seq == 2u);
    CHECK(g_pkts_ev[2].seq == 3u);

    haptics_get_stats(&st);
    CHECK(st.emitted_count == 3u);
    CHECK(st.rate_limited_count == 4u);

    /* 5b. Sliding 1-second burst cap */
    reset_fixture();
    haptics_set_rate_limit(0ULL, 0ULL, 5u);
    g_mock_now_ns = 1000000000LL;
    for (int i = 0; i < 5; i++) {
        g_mock_now_ns = 1000000000LL + (int64_t)i * 100000000LL; /* 1.0s..1.4s */
        CHECK(haptics_trigger_impact(HAPTICS_UI_IMPACT_MEDIUM, 1.0) == HAPTICS_STATUS_OK);
    }
    /* 6th within the same 1 s window blocked */
    g_mock_now_ns = 1999999999LL;
    CHECK(haptics_trigger_impact(HAPTICS_UI_IMPACT_MEDIUM, 1.0) == HAPTICS_STATUS_RATE_LIMITED);
    /* At t = 2.0s, the t = 1.0s event ages out -> allowed */
    g_mock_now_ns = 2000000000LL;
    CHECK(haptics_trigger_impact(HAPTICS_UI_IMPACT_MEDIUM, 1.0) == HAPTICS_STATUS_OK);
    /* Another immediately at t = 2.0s is blocked until t = 2.1s */
    CHECK(haptics_trigger_impact(HAPTICS_UI_IMPACT_MEDIUM, 1.0) == HAPTICS_STATUS_RATE_LIMITED);
    g_mock_now_ns = 2100000000LL;
    CHECK(haptics_trigger_impact(HAPTICS_UI_IMPACT_MEDIUM, 1.0) == HAPTICS_STATUS_OK);

    /* 5c. Unsupported / invalid events never consume rate-limit quota */
    reset_fixture();
    haptics_set_host_caps(HAPTICS_CAP_BIT(HAPTICS_EFFECT_IMPACT_MEDIUM));
    g_mock_now_ns = 5000000000LL;
    CHECK(haptics_trigger_impact(99, 1.0) == HAPTICS_STATUS_INVALID);
    CHECK(haptics_trigger_impact(HAPTICS_UI_IMPACT_MEDIUM, 1.0) == HAPTICS_STATUS_OK);
    CHECK(g_pkt_count == 1);
}

/* ------------------------------------------------------------------ */
/* 6. Host capabilities & explicit unsupported-effect fallbacks        */
/* ------------------------------------------------------------------ */

static void test_capabilities_and_fallbacks(void) {
    haptics_effect_t resolved;
    int used_fb;
    haptics_event_t ev;
    haptics_stats_t st;

    /* 6a. Android API 29+ predefined profile */
    reset_fixture();
    haptics_set_rate_limit(0, 0, 0);
    haptics_set_host_caps(HAPTICS_CAP_ANDROID_PREDEFINED);
    CHECK(haptics_get_host_caps() == HAPTICS_CAP_ANDROID_PREDEFINED);

    /* Supported directly */
    CHECK(haptics_trigger(HAPTICS_EFFECT_IMPACT_LIGHT, 0.8, HAPTICS_SOURCE_IMPACT, 0u, &ev) == HAPTICS_STATUS_OK);
    CHECK(ev.effect == HAPTICS_EFFECT_IMPACT_LIGHT && ev.requested_effect == HAPTICS_EFFECT_IMPACT_LIGHT);
    CHECK((ev.flags & HAPTICS_FLAG_FALLBACK) == 0);

    CHECK(haptics_trigger(HAPTICS_EFFECT_SELECTION, 1.0, HAPTICS_SOURCE_SELECTION, 0u, &ev) == HAPTICS_STATUS_OK);
    CHECK(haptics_trigger(HAPTICS_EFFECT_NOTIFY_SUCCESS, 1.0, HAPTICS_SOURCE_NOTIFICATION, 0u, &ev) == HAPTICS_STATUS_OK);

    /* Unsupported fine-grained styles fall back cleanly with FALLBACK flag */
    CHECK(haptics_trigger(HAPTICS_EFFECT_IMPACT_SOFT, 0.7, HAPTICS_SOURCE_IMPACT, 0u, &ev) == HAPTICS_STATUS_FALLBACK);
    CHECK(ev.requested_effect == HAPTICS_EFFECT_IMPACT_SOFT);
    CHECK(ev.effect == HAPTICS_EFFECT_IMPACT_LIGHT);
    CHECK((ev.flags & HAPTICS_FLAG_FALLBACK) != 0);

    CHECK(haptics_trigger(HAPTICS_EFFECT_IMPACT_RIGID, 0.9, HAPTICS_SOURCE_IMPACT, 0u, &ev) == HAPTICS_STATUS_FALLBACK);
    CHECK(ev.requested_effect == HAPTICS_EFFECT_IMPACT_RIGID);
    CHECK(ev.effect == HAPTICS_EFFECT_IMPACT_HEAVY);
    CHECK((ev.flags & HAPTICS_FLAG_FALLBACK) != 0);

    CHECK(haptics_trigger(HAPTICS_EFFECT_NOTIFY_WARNING, 1.0, HAPTICS_SOURCE_NOTIFICATION, 0u, &ev) == HAPTICS_STATUS_FALLBACK);
    CHECK(ev.effect == HAPTICS_EFFECT_IMPACT_HEAVY);

    CHECK(haptics_trigger(HAPTICS_EFFECT_NOTIFY_ERROR, 1.0, HAPTICS_SOURCE_NOTIFICATION, 0u, &ev) == HAPTICS_STATUS_FALLBACK);
    CHECK(ev.effect == HAPTICS_EFFECT_IMPACT_HEAVY);

    CHECK(haptics_trigger(HAPTICS_EFFECT_LEGACY_PEEK, 0.6, HAPTICS_SOURCE_SYSTEM_SOUND, HAPTICS_FLAG_FROM_SYSTEM_SOUND, &ev) == HAPTICS_STATUS_FALLBACK);
    CHECK(ev.effect == HAPTICS_EFFECT_IMPACT_LIGHT);

    CHECK(haptics_trigger(HAPTICS_EFFECT_LEGACY_POP, 0.85, HAPTICS_SOURCE_SYSTEM_SOUND, HAPTICS_FLAG_FROM_SYSTEM_SOUND, &ev) == HAPTICS_STATUS_FALLBACK);
    CHECK(ev.effect == HAPTICS_EFFECT_IMPACT_MEDIUM);

    CHECK(haptics_trigger(HAPTICS_EFFECT_LEGACY_NOPE, 0.9, HAPTICS_SOURCE_SYSTEM_SOUND, HAPTICS_FLAG_FROM_SYSTEM_SOUND, &ev) == HAPTICS_STATUS_FALLBACK);
    CHECK(ev.effect == HAPTICS_EFFECT_IMPACT_HEAVY);

    /* Verify every emitted fallback wire packet decodes cleanly */
    for (int i = 0; i < g_pkt_count; i++) {
        haptics_event_t dec;
        CHECK(haptics_decode_event(g_pkts_raw[i], HAPTICS_WIRE_SIZE, &dec) == HAPTICS_WIRE_OK);
    }

    haptics_get_stats(&st);
    CHECK(st.emitted_count == 10u);
    CHECK(st.fallback_count == 7u);
    CHECK(st.unsupported_count == 0u);

    /* 6b. Minimal basic vibrator only: subtle ticks refused, impacts degrade */
    reset_fixture();
    haptics_set_rate_limit(0, 0, 0);
    haptics_set_host_caps(HAPTICS_CAP_BASIC_VIBRATOR);
    CHECK(haptics_trigger_selection() == HAPTICS_STATUS_UNSUPPORTED);
    CHECK(haptics_trigger_system_sound(HAPTICS_SSID_PEEK) == HAPTICS_STATUS_UNSUPPORTED);
    CHECK(haptics_trigger_impact(HAPTICS_UI_IMPACT_HEAVY, 1.0) == HAPTICS_STATUS_FALLBACK);
    CHECK(g_pkt_count == 1);
    CHECK(g_pkts_ev[0].effect == HAPTICS_EFFECT_LEGACY_VIBRATE);
    CHECK(g_pkts_ev[0].requested_effect == HAPTICS_EFFECT_IMPACT_HEAVY);

    /* 6c. Device without any vibrator (caps == 0): every effect unsupported */
    reset_fixture();
    haptics_set_rate_limit(0, 0, 0);
    haptics_set_host_caps(HAPTICS_CAP_NONE);
    for (uint32_t eff = 1u; eff <= HAPTICS_EFFECT_MAX; eff++) {
        CHECK(haptics_resolve_effect((haptics_effect_t)eff, HAPTICS_CAP_NONE,
                                     &resolved, &used_fb) == HAPTICS_STATUS_UNSUPPORTED);
        CHECK(resolved == HAPTICS_EFFECT_NONE && used_fb == 0);
        CHECK(haptics_trigger((haptics_effect_t)eff, 1.0, HAPTICS_SOURCE_DIRECT, 0u, NULL)
              == HAPTICS_STATUS_UNSUPPORTED);
    }
    CHECK(g_pkt_count == 0);
    haptics_get_stats(&st);
    CHECK(st.unsupported_count == HAPTICS_EFFECT_MAX);

    /* Invalid effect in resolve */
    CHECK(haptics_resolve_effect(HAPTICS_EFFECT_NONE, HAPTICS_CAP_ALL, &resolved, &used_fb)
          == HAPTICS_STATUS_INVALID);
    CHECK(haptics_resolve_effect((haptics_effect_t)99, HAPTICS_CAP_ALL, &resolved, &used_fb)
          == HAPTICS_STATUS_INVALID);

    /* Invalid source or forbidden flags in trigger */
    CHECK(haptics_trigger(HAPTICS_EFFECT_IMPACT_LIGHT, 1.0, HAPTICS_SOURCE_NONE, 0u, NULL)
          == HAPTICS_STATUS_INVALID);
    CHECK(haptics_trigger(HAPTICS_EFFECT_IMPACT_LIGHT, 1.0, HAPTICS_SOURCE_IMPACT,
                          HAPTICS_FLAG_FALLBACK, NULL) == HAPTICS_STATUS_INVALID);
    CHECK(haptics_trigger(HAPTICS_EFFECT_IMPACT_LIGHT, 1.0, HAPTICS_SOURCE_IMPACT,
                          0x8000u, NULL) == HAPTICS_STATUS_INVALID);
}

/* ------------------------------------------------------------------ */
/* 7. Disabled mode, env gating, observe-only, and sink behavior       */
/* ------------------------------------------------------------------ */

static void test_disabled_and_gating(void) {
    haptics_stats_t st;
    int sink_ctx_tok = 42;

    /* Unset env: opt-in off */
    reset_fixture();
    g_env_haptics = NULL;
    CHECK(haptics_init() == -1);
    CHECK(haptics_hooks_installed() == 0);
    CHECK(haptics_is_enabled() == 0);
    CHECK(haptics_trigger_impact(HAPTICS_UI_IMPACT_LIGHT, 1.0) == HAPTICS_STATUS_DISABLED);
    CHECK(g_pkt_count == 0);

    /* IOSWINE_NO_HAPTICS=1 overrides IOSWINE_HAPTICS=1 */
    reset_fixture();
    g_env_haptics = "1";
    g_env_no_haptics = "1";
    CHECK(haptics_init() == -1);
    CHECK(haptics_hooks_installed() == 0);
    CHECK(haptics_is_enabled() == 0);

    /* IOSWINE_HAPTICS=0 overrides observe */
    reset_fixture();
    g_env_haptics = "0";
    g_env_observe = "1";
    CHECK(haptics_init() == -1);
    CHECK(haptics_hooks_installed() == 0);

    /* Observe-only mode: hooks installed, counted in observed_count (NEVER
     * emitted_count as physical vibration), sink NOT called. */
    reset_fixture();
    g_env_haptics = NULL;
    g_env_observe = "1";
    g_env_trace = "1";
    CHECK(haptics_init() == 0);
    CHECK(haptics_hooks_installed() == 1);
    CHECK(haptics_trigger_impact(HAPTICS_UI_IMPACT_MEDIUM, 0.5) == HAPTICS_STATUS_OBSERVED);
    CHECK(g_pkt_count == 0); /* observe-only does not forward packets */
    haptics_get_stats(&st);
    CHECK(st.emitted_count == 0u);
    CHECK(st.observed_count == 1u);
    CHECK(strstr(g_log_buf, "[haptics] observe req=impact_medium") != NULL);

    /* Guard real missing transport: active mode with NO sink / NO presenter
     * MUST NOT report success or increment emitted_count. */
    reset_fixture();
    haptics_test_configure(&g_ops_no_transport);
    haptics_set_rate_limit(0, 0, 0);
    CHECK(haptics_init() == 0);
    CHECK(haptics_trigger_impact(HAPTICS_UI_IMPACT_LIGHT, 1.0) == HAPTICS_STATUS_NO_TRANSPORT);
    CHECK(haptics_trigger_selection() == HAPTICS_STATUS_NO_TRANSPORT);
    haptics_get_stats(&st);
    CHECK(st.emitted_count == 0u);
    CHECK(st.no_transport_count == 2u);
    /* Attaching a real sink makes active mode succeed immediately. */
    haptics_set_sink(custom_sink_cb, &sink_ctx_tok);
    CHECK(haptics_trigger_impact(HAPTICS_UI_IMPACT_LIGHT, 1.0) == HAPTICS_STATUS_OK);
    CHECK(g_custom_sink_count == 1);
    haptics_get_stats(&st);
    CHECK(st.emitted_count == 1u);
    haptics_set_sink(NULL, NULL);
    g_custom_sink_count = 0;

    /* Strict flag/source rejection in haptics_trigger */
    reset_fixture();
    haptics_set_rate_limit(0, 0, 0);
    CHECK(haptics_trigger(HAPTICS_EFFECT_IMPACT_LIGHT, 1.0, HAPTICS_SOURCE_IMPACT,
                          HAPTICS_FLAG_FROM_SYSTEM_SOUND, NULL) == HAPTICS_STATUS_INVALID);

    /* Runtime guest disable & Android host setting disable */
    reset_fixture();
    haptics_set_rate_limit(0, 0, 0);
    CHECK(haptics_init() == 0);
    CHECK(haptics_is_enabled() == 1 && haptics_host_enabled() == 1);

    haptics_set_enabled(0);
    CHECK(haptics_trigger_impact(HAPTICS_UI_IMPACT_LIGHT, 1.0) == HAPTICS_STATUS_DISABLED);
    haptics_set_enabled(1);

    haptics_set_host_enabled(0); /* simulates Android HAPTIC_FEEDBACK_ENABLED == 0 */
    CHECK(haptics_host_enabled() == 0);
    CHECK(haptics_trigger_notification(HAPTICS_UI_NOTIFY_SUCCESS) == HAPTICS_STATUS_DISABLED);
    CHECK(g_pkt_count == 0);

    haptics_set_host_enabled(1);
    CHECK(haptics_trigger_notification(HAPTICS_UI_NOTIFY_SUCCESS) == HAPTICS_STATUS_OK);
    CHECK(g_pkt_count == 1);

    haptics_get_stats(&st);
    CHECK(st.disabled_count == 2u);
    CHECK(st.emitted_count == 1u);

    /* Send error from transport */
    g_send_rc = -1;
    CHECK(haptics_trigger_impact(HAPTICS_UI_IMPACT_HEAVY, 1.0) == HAPTICS_STATUS_SEND_ERROR);
    haptics_get_stats(&st);
    CHECK(st.send_error_count == 1u);
    g_send_rc = 0;

    /* Runtime custom sink callback */
    haptics_set_sink(custom_sink_cb, &sink_ctx_tok);
    CHECK(haptics_trigger_impact(HAPTICS_UI_IMPACT_RIGID, 0.75) == HAPTICS_STATUS_OK);
    CHECK(g_custom_sink_count == 1);
    CHECK(g_custom_sink_ctx_seen == &sink_ctx_tok);
    {
        haptics_event_t dec;
        CHECK(haptics_decode_event(g_custom_sink_last, HAPTICS_WIRE_SIZE, &dec) == HAPTICS_WIRE_OK);
        CHECK(dec.effect == HAPTICS_EFFECT_IMPACT_RIGID);
        CHECK(dec.intensity == 0.75f);
    }
    haptics_set_sink(NULL, NULL);
}

/* ------------------------------------------------------------------ */
/* 8. End-to-end UIKit ObjC method swizzling                           */
/* ------------------------------------------------------------------ */

static void test_objc_hooks(void) {
    fake_impact_gen_t imp_gen;
    fake_selection_gen_t sel_gen;
    fake_notification_gen_t notif_gen;
    test_point_t pt = { 120.0, 240.0 };

    /* Missing ObjC runtime symbols -> fails cleanly */
    reset_fixture();
    g_provide_objc_syms = 0;
    CHECK(haptics_init() == -1);
    CHECK(haptics_hooks_installed() == 0);

    /* Missing UIKit classes -> fails cleanly */
    reset_fixture();
    g_provide_uikit_classes = 0;
    CHECK(haptics_init() == -1);
    CHECK(haptics_hooks_installed() == 0);

    /* Normal install: all 8 IMPs installed */
    reset_fixture();
    haptics_set_rate_limit(0, 0, 0);
    CHECK(haptics_init() == 0);
    CHECK(haptics_hooks_installed() == 1);
    /* Idempotent second call */
    CHECK(haptics_install_hooks() == 0);

    CHECK(haptics_test_imp_impact() == g_swizzled_impact && g_swizzled_impact != NULL);
    CHECK(haptics_test_imp_impact_intensity() == g_swizzled_impact_intensity && g_swizzled_impact_intensity != NULL);
    CHECK(haptics_test_imp_impact_location() == g_swizzled_impact_loc && g_swizzled_impact_loc != NULL);
    CHECK(haptics_test_imp_impact_intensity_location() == g_swizzled_impact_intensity_loc && g_swizzled_impact_intensity_loc != NULL);
    CHECK(haptics_test_imp_selection() == g_swizzled_sel && g_swizzled_sel != NULL);
    CHECK(haptics_test_imp_selection_location() == g_swizzled_sel_loc && g_swizzled_sel_loc != NULL);
    CHECK(haptics_test_imp_notification() == g_swizzled_notif && g_swizzled_notif != NULL);
    CHECK(haptics_test_imp_notification_location() == g_swizzled_notif_loc && g_swizzled_notif_loc != NULL);

    /* Impact generator hooks across all 5 styles + intensity clamping */
    memset(&imp_gen, 0, sizeof(imp_gen));
    {
        void (*fn_imp)(void *, void *) = (void (*)(void *, void *))g_swizzled_impact;
        void (*fn_imp_i)(void *, void *, double) = (void (*)(void *, void *, double))g_swizzled_impact_intensity;
        void (*fn_imp_l)(void *, void *, test_point_t) = (void (*)(void *, void *, test_point_t))g_swizzled_impact_loc;
        void (*fn_imp_il)(void *, void *, double, test_point_t) =
            (void (*)(void *, void *, double, test_point_t))g_swizzled_impact_intensity_loc;

        imp_gen.style = HAPTICS_UI_IMPACT_LIGHT;
        fn_imp(&imp_gen, &g_sel_impact_tok);
        CHECK(g_orig_impact_calls == 1);
        CHECK(g_pkt_count == 1 && g_pkts_ev[0].effect == HAPTICS_EFFECT_IMPACT_LIGHT && g_pkts_ev[0].intensity == 1.0f);

        imp_gen.style = HAPTICS_UI_IMPACT_SOFT;
        fn_imp_i(&imp_gen, &g_sel_impact_intensity_tok, 1.75); /* clamped to 1.0 */
        CHECK(g_orig_impact_intensity_calls == 1 && g_orig_last_intensity == 1.75);
        CHECK(g_pkt_count == 2 && g_pkts_ev[1].effect == HAPTICS_EFFECT_IMPACT_SOFT && g_pkts_ev[1].intensity == 1.0f);

        imp_gen.style = HAPTICS_UI_IMPACT_RIGID;
        fn_imp_l(&imp_gen, &g_sel_impact_loc_tok, pt);
        CHECK(g_orig_impact_loc_calls == 1);
        CHECK(g_pkt_count == 3 && g_pkts_ev[2].effect == HAPTICS_EFFECT_IMPACT_RIGID && g_pkts_ev[2].intensity == 1.0f);

        imp_gen.style = HAPTICS_UI_IMPACT_HEAVY;
        fn_imp_il(&imp_gen, &g_sel_impact_intensity_loc_tok, 0.25, pt);
        CHECK(g_orig_impact_intensity_loc_calls == 1 && g_orig_last_intensity == 0.25);
        CHECK(g_pkt_count == 4 && g_pkts_ev[3].effect == HAPTICS_EFFECT_IMPACT_HEAVY && g_pkts_ev[3].intensity == 0.25f);

        /* Malformed style ivar value: original IMP still runs, no haptic emitted */
        imp_gen.style = 99;
        fn_imp(&imp_gen, &g_sel_impact_tok);
        CHECK(g_orig_impact_calls == 2);
        CHECK(g_pkt_count == 4);
    }

    /* Selection hook: 23G90 selectionChanged tail-calls selectionChangedAtLocation:.
     * Re-entrancy guard MUST emit exactly ONE event, not two! */
    memset(&sel_gen, 0, sizeof(sel_gen));
    {
        void (*fn_sel)(void *, void *) = (void (*)(void *, void *))g_swizzled_sel;
        void (*fn_sel_l)(void *, void *, test_point_t) = (void (*)(void *, void *, test_point_t))g_swizzled_sel_loc;
        int before = g_pkt_count;

        fn_sel(&sel_gen, &g_sel_sel_tok);
        CHECK(g_orig_sel_calls == 1);
        CHECK(g_orig_sel_loc_calls == 1); /* real tail-call forwarded */
        CHECK(g_pkt_count == before + 1); /* ZERO double-fire */
        CHECK(g_pkts_ev[before].effect == HAPTICS_EFFECT_SELECTION);

        /* Direct selectionChangedAtLocation: also emits once */
        fn_sel_l(&sel_gen, &g_sel_sel_loc_tok, pt);
        CHECK(g_orig_sel_loc_calls == 2);
        CHECK(g_pkt_count == before + 2);
    }

    /* Notification hooks: Success, Warning, Error, invalid */
    memset(&notif_gen, 0, sizeof(notif_gen));
    {
        void (*fn_n)(void *, void *, int64_t) = (void (*)(void *, void *, int64_t))g_swizzled_notif;
        void (*fn_nl)(void *, void *, int64_t, test_point_t) =
            (void (*)(void *, void *, int64_t, test_point_t))g_swizzled_notif_loc;
        int before = g_pkt_count;

        fn_n(&notif_gen, &g_sel_notif_tok, HAPTICS_UI_NOTIFY_SUCCESS);
        fn_nl(&notif_gen, &g_sel_notif_loc_tok, HAPTICS_UI_NOTIFY_WARNING, pt);
        fn_n(&notif_gen, &g_sel_notif_tok, HAPTICS_UI_NOTIFY_ERROR);
        fn_n(&notif_gen, &g_sel_notif_tok, 77); /* invalid */

        CHECK(g_orig_notif_calls == 3);
        CHECK(g_orig_notif_loc_calls == 1);
        CHECK(g_orig_last_notif_type == 77);
        CHECK(g_pkt_count == before + 3);
        CHECK(g_pkts_ev[before + 0].effect == HAPTICS_EFFECT_NOTIFY_SUCCESS);
        CHECK(g_pkts_ev[before + 1].effect == HAPTICS_EFFECT_NOTIFY_WARNING);
        CHECK(g_pkts_ev[before + 2].effect == HAPTICS_EFFECT_NOTIFY_ERROR);
    }

    /* Retryable init/tick: UIKit classes initially absent, appear later. */
    reset_fixture();
    g_provide_uikit_classes = 0;
    CHECK(haptics_init() == -1);
    CHECK(haptics_hooks_installed() == 0);
    g_provide_uikit_classes = 1;
    haptics_tick();
    CHECK(haptics_hooks_installed() == 1);

    /* Re-entrant haptics_trigger() during swizzle must never deadlock */
    reset_fixture();
    haptics_set_rate_limit(0, 0, 0);
    g_trigger_during_swizzle = 1;
    CHECK(haptics_init() == 0);
    CHECK(g_trigger_during_swizzle == 0);
    CHECK(haptics_hooks_installed() == 1);
    CHECK(g_pkt_count == 1 && g_pkts_ev[0].effect == HAPTICS_EFFECT_SELECTION);

    /* Cache UUID validation when _style ivar is missing:
     *   - Unknown cache (UUID mismatch) -> refuse hard-coded 0xa8 offset,
     *     skip UIImpactFeedbackGenerator while still hooking Selection/Notification.
     *   - Verified 23G90 cache UUID -> allow 0xa8 fallback safely. */
    reset_fixture();
    g_provide_style_ivar = 0;
    g_dsc_uuid_matches = 0;
    CHECK(haptics_init() == 0);
    CHECK(haptics_hooks_installed() == 1);
    CHECK(haptics_test_imp_impact() == NULL);
    CHECK(haptics_test_imp_selection() != NULL);
    CHECK(haptics_test_imp_notification() != NULL);

    reset_fixture();
    g_provide_style_ivar = 0;
    g_dsc_uuid_matches = 1;
    haptics_set_rate_limit(0, 0, 0);
    CHECK(haptics_init() == 0);
    CHECK(haptics_test_imp_impact() != NULL);
    memset(&imp_gen, 0, sizeof(imp_gen));
    imp_gen.style = HAPTICS_UI_IMPACT_RIGID;
    ((void (*)(void *, void *))g_swizzled_impact)(&imp_gen, &g_sel_impact_tok);
    CHECK(g_pkt_count == 1 && g_pkts_ev[0].effect == HAPTICS_EFFECT_IMPACT_RIGID);
}

/* ------------------------------------------------------------------ */
/* 9. Concurrency & per-thread re-entrancy isolation                   */
/* ------------------------------------------------------------------ */

typedef struct {
    fake_selection_gen_t *sel_gen;
    fake_impact_gen_t *imp_gen;
    int iterations;
} mt_arg_t;

static void *thread_selection_nested(void *arg) {
    mt_arg_t *a = (mt_arg_t *)arg;
    void (*fn_sel)(void *, void *) = (void (*)(void *, void *))g_swizzled_sel;
    fn_sel(a->sel_gen, &g_sel_sel_tok);
    return NULL;
}

static void *thread_impact_hammer(void *arg) {
    mt_arg_t *a = (mt_arg_t *)arg;
    void (*fn_imp)(void *, void *) = (void (*)(void *, void *))g_swizzled_impact;
    for (int i = 0; i < a->iterations; i++) {
        fn_imp(a->imp_gen, &g_sel_impact_tok);
    }
    return NULL;
}

static void test_concurrency_and_reentrancy(void) {
    fake_selection_gen_t sel_gen;
    fake_impact_gen_t imp_gen;
    pthread_t t_sel;
    pthread_t workers[4];
    mt_arg_t arg;
    haptics_stats_t st;

    /* 9a. Thread A pauses inside selectionChanged's orig (depth=1 on thread A,
     * will then tail-call selectionChangedAtLocation: on thread A). While
     * thread A is paused, thread B triggers UIImpactFeedbackGenerator.
     * Result: thread B MUST NOT be suppressed by thread A, and thread A's
     * nested selectionChangedAtLocation: MUST NOT double-emit! */
    reset_fixture();
    haptics_set_rate_limit(0, 0, 0);
    CHECK(haptics_init() == 0);
    memset(&sel_gen, 0, sizeof(sel_gen));
    memset(&imp_gen, 0, sizeof(imp_gen));
    imp_gen.style = HAPTICS_UI_IMPACT_MEDIUM;
    arg.sel_gen = &sel_gen;
    arg.imp_gen = &imp_gen;
    arg.iterations = 1;

    g_sel_barrier_enabled = 1;
    g_sel_entered_orig = 0;
    g_sel_release_orig = 0;
    CHECK(pthread_create(&t_sel, NULL, thread_selection_nested, &arg) == 0);

    pthread_mutex_lock(&g_test_lock);
    while (!g_sel_entered_orig) {
        pthread_cond_wait(&g_test_cv, &g_test_lock);
    }
    pthread_mutex_unlock(&g_test_lock);

    /* Unrelated concurrent call on main thread while t_sel is mid-orig! */
    ((void (*)(void *, void *))g_swizzled_impact)(&imp_gen, &g_sel_impact_tok);

    pthread_mutex_lock(&g_test_lock);
    g_sel_release_orig = 1;
    pthread_cond_broadcast(&g_test_cv);
    pthread_mutex_unlock(&g_test_lock);
    CHECK(pthread_join(t_sel, NULL) == 0);

    CHECK(g_orig_sel_calls == 1 && g_orig_sel_loc_calls == 1);
    CHECK(g_pkt_count == 2); /* 1 selection (no double-fire) + 1 concurrent impact */
    haptics_get_stats(&st);
    CHECK(st.emitted_count == 2u);
    CHECK(st.per_effect[HAPTICS_EFFECT_SELECTION] == 1u);
    CHECK(st.per_effect[HAPTICS_EFFECT_IMPACT_MEDIUM] == 1u);

    /* 9b. 4-thread concurrent hammer under ASan/UBSan. */
    reset_fixture();
    haptics_set_rate_limit(0, 0, 0);
    CHECK(haptics_init() == 0);
    arg.iterations = 25;
    for (int i = 0; i < 4; i++) {
        CHECK(pthread_create(&workers[i], NULL, thread_impact_hammer, &arg) == 0);
    }
    for (int i = 0; i < 4; i++) {
        CHECK(pthread_join(workers[i], NULL) == 0);
    }
    haptics_get_stats(&st);
    CHECK(st.emitted_count == 100u);
    CHECK(st.per_effect[HAPTICS_EFFECT_IMPACT_MEDIUM] == 100u);
}

int main(void) {
    test_all_feedback_styles();
    test_intensity_clamping();
    test_wire_codec();
    test_wire_fuzz();
    test_rate_limiting();
    test_capabilities_and_fallbacks();
    test_disabled_and_gating();
    test_objc_hooks();
    test_concurrency_and_reentrancy();

    printf("haptics_test: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
