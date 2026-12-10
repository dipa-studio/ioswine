/*
 * haptics_e2e_test.c - Headless end-to-end fixture verifying the real
 * UIKit hook -> haptics.c -> present.c -> Unix socket -> hostpresent
 * pipeline (076, Stage 5 #30).
 *
 * Links the real haptics.c, present.c (via host-shim-present/linux.h),
 * protocol.c, hostpresent.c (-DHOSTPRESENT_LIB), and touch_input.c.
 * No adb, no QEMU, no phone vibration.
 *
 * Covers:
 *   1. Opt-in active presenter: IOSWINE_HAPTICS=1 + present_init_timeout()
 *      negotiates READY.flags, triggers haptics_on_presenter_ready(), and
 *      retries hook install via haptics_tick() on present_present() once
 *      UIKit classes appear.
 *   2. Real UIKit public calls (impactOccurred, impactOccurredWithIntensity:,
 *      selectionChanged with 23G90 tail-call, notificationOccurred:) transmit
 *      validated LE "HPTC" packets to hostpresent's headless receive log and
 *      FIFO dump without double-firing.
 *   3. Partial host capabilities (HAPTICS_CAP_ANDROID_PREDEFINED):
 *      IMPACT_RIGID automatically negotiates fallback -> IMPACT_HEAVY over
 *      the real socket with HAPTICS_FLAG_FALLBACK set.
 *   4. Older peer compatibility (disable_haptics=1, READY.flags=0):
 *      guest sees caps=0, returns HAPTICS_STATUS_UNSUPPORTED without sending
 *      ISWS_MSG_HAPTIC, keeping the frame session healthy.
 *   5. Concurrent PRESENT + HAPTIC socket stress across two pthreads:
 *      proves stream writes never interleave or corrupt framing.
 *   6. Disconnect / missing transport: after present_shutdown(), active
 *      haptics calls return HAPTICS_STATUS_NO_TRANSPORT (never report success).
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "haptics.h"
#include "hostpresent.h"
#include "present.h"
#include "protocol.h"

extern void present_test_set_socket_name(const char *name);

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
/* Minimal mocked UIKit runtime for real public generator calls        */
/* ------------------------------------------------------------------ */

typedef struct {
    uint64_t isa;
    uint8_t pad[0xa0];
    int64_t style;
} fake_impact_t;

typedef struct { uint64_t isa; } fake_sel_t;
typedef struct { uint64_t isa; } fake_notif_t;

static int g_cls_impact, g_cls_sel, g_cls_notif, g_ivar_style;
static int g_sel_imp, g_sel_imp_i, g_sel_imp_l, g_sel_imp_il;
static int g_sel_sel, g_sel_sel_l, g_sel_notif, g_sel_notif_l;
static int g_m_imp, g_m_imp_i, g_m_imp_l, g_m_imp_il;
static int g_m_sel, g_m_sel_l, g_m_notif, g_m_notif_l;

static void *g_imp_impact;
static void *g_imp_impact_i;
static void *g_imp_sel;
static void *g_imp_sel_l;
static void *g_imp_notif;

static int g_uikit_loaded = 0;
static const char *g_env_haptics = "1";
static int64_t g_clock_ns = 1000000000LL;

static void orig_imp(void *s, void *c) { (void)s; (void)c; }
static void orig_imp_i(void *s, void *c, double v) { (void)s; (void)c; (void)v; }
static void orig_imp_l(void *s, void *c, haptics_point_t p) { (void)s; (void)c; (void)p; }
static void orig_imp_il(void *s, void *c, double v, haptics_point_t p) { (void)s; (void)c; (void)v; (void)p; }
static void orig_sel_l(void *s, void *c, haptics_point_t p) { (void)s; (void)c; (void)p; }
static void orig_sel(void *s, void *c) {
    (void)c;
    if (g_imp_sel_l) {
        haptics_point_t null_pt = { 1e300, 1e300 };
        ((void (*)(void *, void *, haptics_point_t))g_imp_sel_l)(s, &g_sel_sel_l, null_pt);
    }
}
static void orig_notif(void *s, void *c, int64_t t) { (void)s; (void)c; (void)t; }
static void orig_notif_l(void *s, void *c, int64_t t, haptics_point_t p) { (void)s; (void)c; (void)t; (void)p; }

static void *e2e_getClass(const char *name) {
    if (!g_uikit_loaded || !name) return NULL;
    if (strcmp(name, "UIImpactFeedbackGenerator") == 0) return &g_cls_impact;
    if (strcmp(name, "UISelectionFeedbackGenerator") == 0) return &g_cls_sel;
    if (strcmp(name, "UINotificationFeedbackGenerator") == 0) return &g_cls_notif;
    return NULL;
}

static void *e2e_sel(const char *name) {
    if (!name) return NULL;
    if (strcmp(name, "impactOccurred") == 0) return &g_sel_imp;
    if (strcmp(name, "impactOccurredWithIntensity:") == 0) return &g_sel_imp_i;
    if (strcmp(name, "impactOccurredAtLocation:") == 0) return &g_sel_imp_l;
    if (strcmp(name, "impactOccurredWithIntensity:atLocation:") == 0) return &g_sel_imp_il;
    if (strcmp(name, "selectionChanged") == 0) return &g_sel_sel;
    if (strcmp(name, "selectionChangedAtLocation:") == 0) return &g_sel_sel_l;
    if (strcmp(name, "notificationOccurred:") == 0) return &g_sel_notif;
    if (strcmp(name, "notificationOccurred:atLocation:") == 0) return &g_sel_notif_l;
    return NULL;
}

static void *e2e_method(void *cls, void *sel) {
    if (cls == &g_cls_impact) {
        if (sel == &g_sel_imp) return &g_m_imp;
        if (sel == &g_sel_imp_i) return &g_m_imp_i;
        if (sel == &g_sel_imp_l) return &g_m_imp_l;
        if (sel == &g_sel_imp_il) return &g_m_imp_il;
    } else if (cls == &g_cls_sel) {
        if (sel == &g_sel_sel) return &g_m_sel;
        if (sel == &g_sel_sel_l) return &g_m_sel_l;
    } else if (cls == &g_cls_notif) {
        if (sel == &g_sel_notif) return &g_m_notif;
        if (sel == &g_sel_notif_l) return &g_m_notif_l;
    }
    return NULL;
}

static void *e2e_setImp(void *m, void *imp) {
    if (m == &g_m_imp) { g_imp_impact = imp; return (void *)orig_imp; }
    if (m == &g_m_imp_i) { g_imp_impact_i = imp; return (void *)orig_imp_i; }
    if (m == &g_m_imp_l) return (void *)orig_imp_l;
    if (m == &g_m_imp_il) return (void *)orig_imp_il;
    if (m == &g_m_sel) { g_imp_sel = imp; return (void *)orig_sel; }
    if (m == &g_m_sel_l) { g_imp_sel_l = imp; return (void *)orig_sel_l; }
    if (m == &g_m_notif) { g_imp_notif = imp; return (void *)orig_notif; }
    if (m == &g_m_notif_l) return (void *)orig_notif_l;
    return NULL;
}

static void *e2e_ivar(void *cls, const char *name) {
    if (cls == &g_cls_impact && name && strcmp(name, "_style") == 0) return &g_ivar_style;
    return NULL;
}

static intptr_t e2e_ivar_off(void *iv) {
    return (iv == &g_ivar_style) ? (intptr_t)offsetof(fake_impact_t, style) : -1;
}

static void *e2e_dlsym(const char *name) {
    if (!name) return NULL;
    if (strcmp(name, "objc_getClass") == 0) return (void *)e2e_getClass;
    if (strcmp(name, "sel_registerName") == 0) return (void *)e2e_sel;
    if (strcmp(name, "class_getInstanceMethod") == 0) return (void *)e2e_method;
    if (strcmp(name, "method_setImplementation") == 0) return (void *)e2e_setImp;
    if (strcmp(name, "class_getInstanceVariable") == 0) return (void *)e2e_ivar;
    if (strcmp(name, "ivar_getOffset") == 0) return (void *)e2e_ivar_off;
    return NULL;
}

static const char *e2e_getenv(const char *name) {
    if (name && strcmp(name, "IOSWINE_HAPTICS") == 0) return g_env_haptics;
    return NULL;
}

static int64_t e2e_now_ns(void) {
    return __atomic_add_fetch(&g_clock_ns, 100000000LL, __ATOMIC_RELAXED); /* +100 ms per call */
}

static uint64_t e2e_tid(void) {
    return (uint64_t)(uintptr_t)pthread_self();
}

/* Note: send_packet_fn is NULL so haptics.c MUST route through the REAL
 * present.c active presenter socket! */
static const haptics_test_ops_t g_e2e_ops = {
    .dlsym_fn = e2e_dlsym,
    .getenv_fn = e2e_getenv,
    .now_ns_fn = e2e_now_ns,
    .send_packet_fn = NULL,
    .log_fn = NULL,
    .tid_fn = e2e_tid,
    .dsc_uuid_matches_23g90_fn = NULL,
};

static int write_ctl(const char *ctl_path, const char *cmd) {
    int fd = open(ctl_path, O_WRONLY);
    if (fd < 0) return -1;
    size_t len = strlen(cmd);
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, cmd + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            close(fd);
            return -1;
        }
        off += (size_t)n;
    }
    close(fd);
    return 0;
}

static int wait_haptic_count(hostpresent_ctx_t *hp, uint64_t want, int timeout_ms) {
    for (int i = 0; i < timeout_ms; i += 5) {
        if (hostpresent_haptic_count(hp) >= want) return 0;
        struct timespec ts = { 0, 5000000L };
        nanosleep(&ts, NULL);
    }
    return -1;
}

/* Concurrent stream-interleaving stress thread. */
static void *haptic_spam_thread(void *arg) {
    int n = *(int *)arg;
    for (int i = 0; i < n; i++) {
        (void)haptics_trigger_impact(HAPTICS_UI_IMPACT_LIGHT, 0.5);
    }
    return NULL;
}

int main(void) {
    const char *tmp = getenv("TMPDIR");
    if (!tmp || !tmp[0]) tmp = "build/tmp";
    mkdir(tmp, 0777);

    char sock[64], ctl[256], out[256], hlog[256], hdump[256];
    snprintf(sock, sizeof(sock), "ioswine-hp-e2e-%d", (int)getpid());
    snprintf(ctl, sizeof(ctl), "%s/hp-e2e-%d.ctl", tmp, (int)getpid());
    snprintf(out, sizeof(out), "%s/hp-e2e-%d.png", tmp, (int)getpid());
    snprintf(hlog, sizeof(hlog), "%s/hp-e2e-%d.log", tmp, (int)getpid());
    snprintf(hdump, sizeof(hdump), "%s/hp-e2e-%d.dump", tmp, (int)getpid());
    unlink(ctl); unlink(out); unlink(hlog); unlink(hdump);

    /* 1. Start headless hostpresent with Android predefined caps (Soft/Rigid
     *    unadvertised so fallback negotiation is exercised end-to-end!). */
    hostpresent_cfg_t cfg = {
        .socket_name = sock,
        .ctl_path = ctl,
        .out_path = out,
        .haptic_log_path = hlog,
        .haptic_caps_set = 1,
        .haptic_caps = HAPTICS_CAP_ANDROID_PREDEFINED
    };
    hostpresent_ctx_t *hp = hostpresent_start(&cfg);
    CHECK(hp != NULL);
    if (!hp) return 1;

    haptics_test_reset();
    haptics_test_configure(&g_e2e_ops);
    g_uikit_loaded = 0; /* simulate UIKit not loaded yet at READY time */
    g_env_haptics = "1";
    present_test_set_socket_name(sock);

    /* Connect presenter -> READY negotiates HAPTICS_CAP_ANDROID_PREDEFINED.
     * UIKit isn't loaded yet, so hooks are still 0 after READY. */
    CHECK(present_init_timeout(64, 64, 5000) == 0);
    CHECK(present_peer_supports_haptics() == 1);
    CHECK(present_peer_haptic_caps() == HAPTICS_CAP_ANDROID_PREDEFINED);
    CHECK(haptics_get_host_caps() == HAPTICS_CAP_ANDROID_PREDEFINED);
    CHECK(haptics_hooks_installed() == 0);

    /* UIKit finishes loading before frame 0 presents -> present_present()
     * calls haptics_tick() which retries haptics_init() and installs hooks! */
    g_uikit_loaded = 1;
    CHECK(present_present(0, NULL, 0) == 0);
    {
        int64_t vs = 0;
        CHECK(present_wait_vsync(&vs, 5000) == 0);
    }
    CHECK(haptics_hooks_installed() == 1);

    /* 2. Drive real public UIKit generator calls through the swizzled IMPs! */
    {
        fake_impact_t imp = { .style = HAPTICS_UI_IMPACT_LIGHT };
        fake_sel_t sel = { 0 };
        fake_notif_t notif = { 0 };

        /* Direct Light impact */
        ((void (*)(void *, void *))g_imp_impact)(&imp, &g_sel_imp);
        /* Rigid impact -> fallback to Heavy over real socket! */
        imp.style = HAPTICS_UI_IMPACT_RIGID;
        ((void (*)(void *, void *, double))g_imp_impact_i)(&imp, &g_sel_imp_i, 0.8);
        /* Selection (23G90 tail-call to selectionChangedAtLocation:) -> 1 event! */
        ((void (*)(void *, void *))g_imp_sel)(&sel, &g_sel_sel);
        /* Notification Success -> direct! */
        ((void (*)(void *, void *, int64_t))g_imp_notif)(&notif, &g_sel_notif, HAPTICS_UI_NOTIFY_SUCCESS);
    }

    CHECK(wait_haptic_count(hp, 4u, 2000) == 0);
    CHECK(hostpresent_haptic_count(hp) == 4u);
    {
        isws_haptic_t last;
        CHECK(hostpresent_last_haptic(hp, &last) == 1);
        CHECK(last.effect == ISWS_HAPTIC_EFFECT_NOTIFY_SUCCESS);
        CHECK(last.seq == 4u);
    }

    /* Verify headless append log + FIFO snapshot contain all 4 events + fallback flag! */
    {
        char cmd[512];
        snprintf(cmd, sizeof(cmd), "haptics %s\n", hdump);
        CHECK(write_ctl(ctl, cmd) == 0);
        for (int i = 0; i < 200 && access(hdump, F_OK) != 0; i++) {
            struct timespec ts = { 0, 5000000L };
            nanosleep(&ts, NULL);
        }
        FILE *fp = fopen(hdump, "r");
        char buf[2048];
        size_t n = 0;
        CHECK(fp != NULL);
        if (fp) {
            n = fread(buf, 1, sizeof(buf) - 1, fp);
            buf[n] = '\0';
            fclose(fp);
            CHECK(strstr(buf, "count=4") != NULL);
            CHECK(strstr(buf, "effect=1 requested=1 source=1") != NULL);
            /* Rigid (5) -> Heavy (3) with FALLBACK (0x1) | RESPECT_SYSTEM_SETTINGS (0x2) = 0x3 */
            CHECK(strstr(buf, "effect=3 requested=5 source=1 flags=0x3") != NULL);
            CHECK(strstr(buf, "effect=6 requested=6 source=2") != NULL);
            CHECK(strstr(buf, "effect=7 requested=7 source=3") != NULL);
        }
    }

    /* 3. Concurrent PRESENT + HAPTIC write interleaving stress test! */
    haptics_set_rate_limit(0, 0, 0);
    {
        pthread_t th;
        int n_haptics = 40;
        uint64_t before = hostpresent_haptic_count(hp);
        CHECK(pthread_create(&th, NULL, haptic_spam_thread, &n_haptics) == 0);
        for (int f = 0; f < 30; f++) {
            int64_t vs = 0;
            CHECK(present_present(f & 1, NULL, 0) == 0);
            CHECK(present_wait_vsync(&vs, 5000) == 0);
        }
        CHECK(pthread_join(th, NULL) == 0);
        CHECK(wait_haptic_count(hp, before + (uint64_t)n_haptics, 2000) == 0);
        CHECK(hostpresent_haptic_count(hp) == before + (uint64_t)n_haptics);
        CHECK(present_connected() == 1); /* zero framing corruption! */
    }

    /* 4. After disconnect, active mode MUST return NO_TRANSPORT (never OK!). */
    present_shutdown();
    CHECK(present_connected() == 0);
    CHECK(haptics_trigger_impact(HAPTICS_UI_IMPACT_MEDIUM, 1.0) == HAPTICS_STATUS_NO_TRANSPORT);
    {
        haptics_stats_t st;
        haptics_get_stats(&st);
        CHECK(st.no_transport_count == 1u);
    }

    hostpresent_stop(hp);
    unlink(ctl); unlink(out); unlink(hlog); unlink(hdump);

    /* 5. Older peer (disable_haptics=1 -> READY.flags=0): guest automatically
     *    sees caps=0, returns UNSUPPORTED without sending ISWS_MSG_HAPTIC,
     *    and the frame session stays 100% healthy. */
    {
        hostpresent_cfg_t leg_cfg = {
            .socket_name = sock,
            .ctl_path = ctl,
            .out_path = out,
            .disable_haptics = 1
        };
        hostpresent_ctx_t *hp_leg = hostpresent_start(&leg_cfg);
        CHECK(hp_leg != NULL);
        if (hp_leg) {
            haptics_test_reset();
            haptics_test_configure(&g_e2e_ops);
            g_uikit_loaded = 1;
            present_test_set_socket_name(sock);
            CHECK(present_init_timeout(64, 64, 5000) == 0);
            CHECK(present_peer_supports_haptics() == 0);
            CHECK(haptics_get_host_caps() == HAPTICS_CAP_NONE);
            CHECK(haptics_trigger_impact(HAPTICS_UI_IMPACT_LIGHT, 1.0) == HAPTICS_STATUS_UNSUPPORTED);
            CHECK(present_connected() == 1);
            CHECK(present_present(0, NULL, 0) == 0);
            {
                int64_t vs = 0;
                CHECK(present_wait_vsync(&vs, 5000) == 0);
            }
            CHECK(hostpresent_haptic_count(hp_leg) == 0u);
            present_shutdown();
            hostpresent_stop(hp_leg);
        }
        unlink(ctl); unlink(out);
    }

    present_test_set_socket_name(NULL);
    printf("haptics_e2e_test: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
