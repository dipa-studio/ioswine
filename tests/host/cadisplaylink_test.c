/*
 * cadisplaylink_test.c - host test for the ioswine 021 lane 02
 * CADisplayLink machinery in cadisplay.{c,h}.
 *
 * What it proves:
 *  (a) the main display exists with bounds 360x800 pt at scale 4
 *      (1440x3200 @ 4.0) once cadisplay_init ran, and
 *      lsk_cadisplay_has_display tracks it;
 *  (b) a display link created through the hooked factory fires N
 *      times for N vsync ticks, with monotonic timestamps and
 *      targetTimestamp - timestamp equal to the frame period;
 *  (c) displayLinkWithDisplay: with a nil display (or a display
 *      whose backing is NULL) returns a working link instead of
 *      faulting: the mock "real" factory models the +84
 *      dereference in QuartzCore 26.6.2 (it records a fault where
 *      the device segfaults), and the hooked factory returns a
 *      link in both cases.
 *
 * The mock ObjC runtime below is deliberately small: one class
 * (CADisplayLink) with a class-method table and an instance-method
 * table, selector interning by name (the real runtime interns
 * selectors, so pointer identity holds across translation units),
 * and a pending list standing in for the main queue (the test
 * pumps it by hand, which is what proves the delivery is async).
 *
 * Build (plain):
 *   cc -std=gnu11 -O1 -g -w -DCADISPLAYLINK_HOST_TEST=1 -iquote srcc \
 *      -iquote tests/host tests/host/cadisplaylink_test.c srcc/cadisplay.c \
 *      -o /tmp/cadisplaylink_test
 * Build (ASan+UBSan): add -fsanitize=address,undefined
 *      -fno-sanitize-recover=all.
 * Wired into tools/host_tests.sh as cadisplaylink_test.
 *
 * RED check: against the unpatched tree this file does not link
 * (lsk_cadisplay_vsync_tick, lsk_cadisplay_has_display,
 * cadisplay_link_install_hooks, cadisplay_link_stats and the
 * cadisplay_link_test_* helpers do not exist), and the mock "real"
 * factory faults on a nil display, which is the device crash (B)
 * reproduced in miniature. Verified by building against a pristine
 * base copy; see CHANGES-02-cadisplay.md.
 *
 * No em dashes are used in this file.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <assert.h>
#include <pthread.h>

#include "cadisplay.h"

/* ------------------------------------------------------------------ */
/* Check harness                                                        */
/* ------------------------------------------------------------------ */

static int g_checks;
static int g_failures;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        g_failures++; \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

#define CHECK_EQ_LL(a, b) do { \
    g_checks++; \
    { long long _a = (long long)(a); long long _b = (long long)(b); \
      if (_a != _b) { \
          g_failures++; \
          fprintf(stderr, "FAIL %s:%d: %s == %lld, expected %lld\n", \
                  __FILE__, __LINE__, #a, _a, _b); \
      } } \
} while (0)

#define CHECK_NEAR_DBL(a, b, eps) do { \
    g_checks++; \
    { double _a = (double)(a); double _b = (double)(b); double _d = _a - _b; \
      if (_d < 0) _d = -_d; \
      if (_d > (double)(eps)) { \
          g_failures++; \
          fprintf(stderr, "FAIL %s:%d: %s == %f, expected %f (+/-%f)\n", \
                  __FILE__, __LINE__, #a, _a, _b, (double)(eps)); \
      } } \
} while (0)

static int streq(const char *a, const char *b) {
    return strcmp(a, b) == 0;
}

/* ------------------------------------------------------------------ */
/* Mock present.c / iosurface.c (only what cadisplay.c references)      */
/* ------------------------------------------------------------------ */

static uint8_t mock_fb0[4320u * 2400u];
static uint8_t mock_fb1[4320u * 2400u];
static int mock_connected = 1;
static uint32_t mock_stride = 5760;
static int64_t mock_last_vsync_ns = -1;
static uint64_t mock_last_frame_id = (uint64_t)-1;
static isws_info_t mock_info;

int present_connected(void) { return mock_connected; }

uint8_t *present_framebuffer(int index) {
    if (!mock_connected) return NULL;
    if (index == 0) return mock_fb0;
    if (index == 1) return mock_fb1;
    return NULL;
}

uint32_t present_stride(void) { return mock_stride; }

int present_present(int index, const isws_rect_t *damage, uint32_t damage_count) {
    (void)damage;
    (void)damage_count;
    if (index < 0 || index > 1) return -1;
    return 0;
}

int64_t present_last_vsync_ns(void) { return mock_last_vsync_ns; }
uint64_t present_last_frame_id(void) { return mock_last_frame_id; }
isws_info_t present_last_info(void) { return mock_info; }
int present_buffer_fd(int index) { (void)index; return -1; }

int iosurface_get_surface(uint32_t surface_id, iosurface_surface *out) {
    (void)surface_id;
    (void)out;
    return KERN_INVALID_NAME;
}

int iosurface_fd(uint32_t surface_id, int *fd_out) {
    (void)surface_id;
    if (fd_out) *fd_out = -1;
    return KERN_INVALID_NAME;
}

uint32_t iosurface_surface_count(void) { return 0; }

/* ------------------------------------------------------------------ */
/* Mock ObjC runtime                                                    */
/* ------------------------------------------------------------------ */

#define MOCK_MAX_SELS 64
#define MOCK_MAX_METHODS 32
#define MOCK_MAX_OBJECTS 128
#define MOCK_MAX_PENDING 256
#define MOCK_MAX_MSGSEND_LOG 512

static const char *mock_sels[MOCK_MAX_SELS];
static unsigned int mock_sel_n;
static int mock_stress_mode;
static char stress_mode_a, stress_mode_b;
static pthread_mutex_t mock_stress_mu = PTHREAD_MUTEX_INITIALIZER;

static void *mock_sel_register(const char *name) {
    unsigned int i;
    if (!name) return NULL;
    if (mock_stress_mode) pthread_mutex_lock(&mock_stress_mu);
    for (i = 0; i < mock_sel_n; i++) {
        if (streq(mock_sels[i], name)) {
            void *res = (void *)mock_sels[i];
            if (mock_stress_mode) pthread_mutex_unlock(&mock_stress_mu);
            return res;
        }
    }
    if (mock_sel_n >= MOCK_MAX_SELS) {
        if (mock_stress_mode) pthread_mutex_unlock(&mock_stress_mu);
        return NULL;
    }
    mock_sels[mock_sel_n] = name;
    void *res = (void *)mock_sels[mock_sel_n++];
    if (mock_stress_mode) pthread_mutex_unlock(&mock_stress_mu);
    return res;
}

static const char *mock_sel_name(void *sel) {
    return (const char *)sel;
}

typedef struct {
    const char *sel;
    void *imp;
} mock_method_t;

typedef struct {
    const char *name;
    mock_method_t class_methods[MOCK_MAX_METHODS];
    unsigned int class_method_n;
    mock_method_t instance_methods[MOCK_MAX_METHODS];
    unsigned int instance_method_n;
} mock_class_t;

static mock_class_t mock_dl_class;
static mock_class_t mock_nsobject_class;
static mock_class_t mock_screen_class, mock_fbs_class;
static int mock_screen_test;
static int mock_mrc_test;
static char mock_decoded_configs[2];
static unsigned mock_decoded_count;
static void *mock_discarded_config;

/* w22: FBSDisplayMonitor + non-main run loop mocks. */
static int mock_fbs_test;
static mock_class_t mock_monitor_class, mock_cadisplay_class, mock_nsset_class, mock_nsrunloop_class;
static unsigned long mock_display_count;
static char mock_displays_arr, mock_cfg_obj, mock_ident_obj, mock_other_ident, mock_set_obj, mock_orig_set_obj;
static char mock_main_rl_obj, mock_js_rl_obj, mock_js_cfrl, mock_common_modes_tok;
static void *mock_common_modes = &mock_common_modes_tok;
static void *mock_set_arg;
static int mock_cf_enabled;

static mock_method_t *mock_method_find(mock_method_t *table, unsigned int n, void *sel) {
    unsigned int i;
    for (i = 0; i < n; i++) {
        if ((void *)table[i].sel == sel) return &table[i];
    }
    return NULL;
}

static void mock_class_add(mock_class_t *cls, const char *sel_name, void *imp, int is_class) {
    mock_method_t *table;
    unsigned int *n;
    void *sel = mock_sel_register(sel_name);
    if (is_class) {
        table = cls->class_methods;
        n = &cls->class_method_n;
    } else {
        table = cls->instance_methods;
        n = &cls->instance_method_n;
    }
    if (*n >= MOCK_MAX_METHODS) return;
    table[*n].sel = (const char *)sel;
    table[*n].imp = imp;
    (*n)++;
}

static void *mock_objc_getClass(const char *name) {
    if (!name) return NULL;
    if (streq(name, "CADisplayLink")) return (void *)&mock_dl_class;
    if (mock_mrc_test && streq(name, "NSObject")) return (void *)&mock_nsobject_class;
    if (mock_screen_test && streq(name, "UIScreen")) return &mock_screen_class;
    if (mock_screen_test && streq(name, "FBSDisplayConfiguration")) return &mock_fbs_class;
    if (mock_fbs_test) {
        if (streq(name, "FBSDisplayConfiguration")) return &mock_fbs_class;
        if (streq(name, "FBSDisplayMonitor")) return &mock_monitor_class;
        if (streq(name, "CADisplay")) return &mock_cadisplay_class;
        if (streq(name, "NSObject")) return &mock_nsobject_class;
        if (streq(name, "NSSet")) return &mock_nsset_class;
    }
    if (mock_cf_enabled && streq(name, "NSRunLoop")) return &mock_nsrunloop_class;
    return NULL;
}

static void *mock_class_getClassMethod(void *cls, void *sel) {
    mock_class_t *c = (mock_class_t *)cls;
    mock_method_t *m;
    if (!c || !sel) return NULL;
    m = mock_method_find(c->class_methods, c->class_method_n, sel);
    return (void *)m;
}

static void *mock_class_getInstanceMethod(void *cls, void *sel) {
    mock_class_t *c = (mock_class_t *)cls;
    mock_method_t *m;
    if (!c || !sel) return NULL;
    m = mock_method_find(c->instance_methods, c->instance_method_n, sel);
    return (void *)m;
}

static void *mock_method_setImplementation(void *method, void *imp) {
    mock_method_t *m = (mock_method_t *)method;
    void *old;
    if (!m) return NULL;
    old = m->imp;
    m->imp = imp;
    if (mock_screen_test && streq(m->sel, "initWithDisplayConfiguration:forceMainScreen:"))
        assert(cadisplay_link_install_hooks() == -1); /* IPC retry inside the setter */
    return old;
}

static void *mock_method_getImplementation(void *method) {
    mock_method_t *m = (mock_method_t *)method;
    if (!m) return NULL;
    return m->imp;
}

/* Fake objects: distinct addresses from a static pool. Nothing
 * ever dereferences them; they are identity tokens only. */
static uint64_t mock_objects[MOCK_MAX_OBJECTS];
static int mock_obj_rc[MOCK_MAX_OBJECTS];
static int mock_obj_dealloced[MOCK_MAX_OBJECTS];
static void *mock_arp[MOCK_MAX_OBJECTS];
static unsigned int mock_arp_n;
static unsigned int mock_object_n;
static int mock_link_retains;
static int mock_orig_dealloc_calls;

static int mock_obj_index(void *obj) {
    uintptr_t base = (uintptr_t)&mock_objects[0];
    uintptr_t p = (uintptr_t)obj;
    if (p < base || p >= (uintptr_t)&mock_objects[MOCK_MAX_OBJECTS]) return -1;
    if (((p - base) % sizeof(mock_objects[0])) != 0) return -1;
    return (int)((p - base) / sizeof(mock_objects[0]));
}

/* Stress-test heap objects (used only when mock_stress_mode == 1): real
 * malloc/free refcounted links and targets so ASan catches any UAF/double-free
 * across concurrent threads. */
#define STRESS_OBJ_MAGIC 0x57A5E0B100C0FFEEULL
typedef struct {
    uint64_t magic;
    int kind; /* 1 = target, 2 = link */
    int rc;
} stress_obj_t;

static int stress_live_targets;
static int stress_live_links;
static int stress_fires;
static int stress_bad_magic;
static int stress_cf_live_srcs;
static int stress_cf_rl_rc;

typedef struct stress_cf_src {
    long version;
    void *info;
    void (*perform)(void *);
    void *rl;
    void *modes[8];
    unsigned mode_n;
    int signalled;
    int invalidated;
    int rc;
    int in_list;
} stress_cf_src_t;

#define STRESS_MAX_CF_LIST 128
static stress_cf_src_t *stress_cf_list[STRESS_MAX_CF_LIST];
static unsigned stress_cf_list_n;

#define STRESS_MAX_PENDING 4096
typedef struct {
    void *ctx;
    void (*fn)(void *);
} mock_pending_t;
static mock_pending_t stress_pending[STRESS_MAX_PENDING];
static unsigned stress_pending_head;
static unsigned stress_pending_tail;
static unsigned stress_pending_count;

static void *stress_alloc_obj(int kind) {
    stress_obj_t *o = (stress_obj_t *)malloc(sizeof(*o));
    assert(o != NULL);
    o->magic = STRESS_OBJ_MAGIC;
    o->kind = kind;
    o->rc = 1;
    pthread_mutex_lock(&mock_stress_mu);
    if (kind == 1) stress_live_targets++;
    else stress_live_links++;
    pthread_mutex_unlock(&mock_stress_mu);
    return o;
}

static void *mock_alloc_object(void) {
    if (mock_object_n >= MOCK_MAX_OBJECTS) return NULL;
    unsigned int idx = mock_object_n++;
    mock_obj_rc[idx] = 1;
    mock_obj_dealloced[idx] = 0;
    return (void *)&mock_objects[idx];
}

static void *mock_class_createInstance(void *cls, size_t extra) {
    (void)cls;
    (void)extra;
    if (mock_stress_mode) return stress_alloc_obj(2);
    return mock_alloc_object();
}

/* ------------------------------------------------------------------ */
/* Mock dispatch (main queue as a pending list)                         */
/* ------------------------------------------------------------------ */

static mock_pending_t mock_pending[MOCK_MAX_PENDING];
static unsigned int mock_pending_n;
static uint64_t mock_main_queue_token = 0x5151;

static void *mock_dispatch_get_main_queue(void) {
    return (void *)&mock_main_queue_token;
}

static void mock_dispatch_async_f(void *queue, void *ctx, void (*fn)(void *)) {
    if (mock_stress_mode) {
        assert(queue == mock_dispatch_get_main_queue());
        pthread_mutex_lock(&mock_stress_mu);
        if (stress_pending_count < STRESS_MAX_PENDING) {
            stress_pending[stress_pending_tail].ctx = ctx;
            stress_pending[stress_pending_tail].fn = fn;
            stress_pending_tail = (stress_pending_tail + 1) % STRESS_MAX_PENDING;
            stress_pending_count++;
        }
        pthread_mutex_unlock(&mock_stress_mu);
        return;
    }
    CHECK(queue == mock_dispatch_get_main_queue());
    if (mock_pending_n >= MOCK_MAX_PENDING) return;
    mock_pending[mock_pending_n].ctx = ctx;
    mock_pending[mock_pending_n].fn = fn;
    mock_pending_n++;
}

/* Run every pending main-queue block, in order. Returns the number
 * of blocks run. */
static unsigned int mock_pump_main_queue(void) {
    unsigned int n = mock_pending_n;
    unsigned int i;
    mock_pending_n = 0;
    for (i = 0; i < n; i++) {
        if (mock_pending[i].fn) mock_pending[i].fn(mock_pending[i].ctx);
    }
    return n;
}

/* ------------------------------------------------------------------ */
/* Mock objc_msgSend: records target/selector/arg, and invokes the     */
/* registered fire handler for the test target.                         */
/* ------------------------------------------------------------------ */

typedef struct {
    void *target;
    void *sel;
    void *arg;
} mock_msgsend_t;

static mock_msgsend_t mock_msgsend_log[MOCK_MAX_MSGSEND_LOG];
static unsigned int mock_msgsend_n;
static void *mock_target_obj;
static void *mock_fire_sel;
static unsigned int mock_target_fires;
static void *mock_target_last_link;
static void (*mock_on_fire)(void *);
static int mock_retains;

static void *mock_retain(void *obj) {
    if (mock_stress_mode) {
        if (!obj) return NULL;
        if (obj == &mock_common_modes_tok || obj == &stress_mode_a || obj == &stress_mode_b) return obj;
        stress_obj_t *o = (stress_obj_t *)obj;
        pthread_mutex_lock(&mock_stress_mu);
        if (o->magic != STRESS_OBJ_MAGIC || o->rc <= 0) stress_bad_magic++;
        else o->rc++;
        pthread_mutex_unlock(&mock_stress_mu);
        return obj;
    }
    int idx = mock_obj_index(obj);
    if (idx > 0) { /* slot 0 is mock_target_obj; slots >= 1 are CADisplayLink instances */
        mock_obj_rc[idx]++;
        mock_link_retains++;
        return obj;
    }
    mock_retains++;
    return obj;
}
static void mock_release(void *obj) {
    if (mock_stress_mode) {
        if (!obj) return;
        if (obj == &mock_common_modes_tok || obj == &stress_mode_a || obj == &stress_mode_b) return;
        stress_obj_t *o = (stress_obj_t *)obj;
        int do_free = 0;
        int kind = 0;
        pthread_mutex_lock(&mock_stress_mu);
        if (o->magic != STRESS_OBJ_MAGIC || o->rc <= 0) {
            stress_bad_magic++;
        } else {
            o->rc--;
            if (o->rc == 0) {
                kind = o->kind;
                do_free = 1;
            }
        }
        pthread_mutex_unlock(&mock_stress_mu);
        if (do_free) {
            if (kind == 2) {
                void (*dealloc_imp)(void *, void *) =
                    (void (*)(void *, void *))cadisplay_link_test_imp("dealloc", 0);
                if (dealloc_imp) dealloc_imp(obj, mock_sel_register("dealloc"));
            }
            pthread_mutex_lock(&mock_stress_mu);
            o->magic = 0xDEADBEEFDEADBEEFULL;
            if (kind == 1) stress_live_targets--;
            else stress_live_links--;
            pthread_mutex_unlock(&mock_stress_mu);
            free(o);
        }
        return;
    }
    if (obj == &mock_decoded_configs[0] || obj == &mock_decoded_configs[1]) {
        mock_discarded_config = obj;
        return;
    }
    int idx = mock_obj_index(obj);
    if (idx > 0) {
        mock_obj_rc[idx]--;
        if (!mock_mrc_test) {
            mock_link_retains--;
            return;
        }
        if (mock_obj_rc[idx] == 0) {
            mock_obj_dealloced[idx] = 1;
            void (*dealloc_imp)(void *, void *) =
                (void (*)(void *, void *))cadisplay_link_test_imp("dealloc", 0);
            if (dealloc_imp) dealloc_imp(obj, mock_sel_register("dealloc"));
        }
        return;
    }
    mock_retains--;
}
static void *mock_autorelease(void *obj) {
    if (mock_arp_n < MOCK_MAX_OBJECTS) mock_arp[mock_arp_n++] = obj;
    return obj;
}
static void mock_drain_arp(void) {
    unsigned int n = mock_arp_n;
    mock_arp_n = 0;
    for (unsigned int i = 0; i < n; i++) mock_release(mock_arp[i]);
}
static void mock_orig_dealloc(void *self, void *sel) {
    (void)self; (void)sel;
    mock_orig_dealloc_calls++;
}

static void *mock_fbs_send(void *target, const char *sel, void *arg, int *handled);
static void *mock_msgsend(void *target, void *sel, void *arg) {
    int handled = 0;
    void *ret = mock_fbs_send(target, (const char *)sel, arg, &handled);
    if (handled) return ret;
    if (mock_stress_mode) {
        if (sel == mock_fire_sel) {
            stress_obj_t *t = (stress_obj_t *)target;
            stress_obj_t *l = (stress_obj_t *)arg;
            pthread_mutex_lock(&mock_stress_mu);
            if (!t || t->magic != STRESS_OBJ_MAGIC || t->kind != 1 || t->rc <= 0 ||
                !l || l->magic != STRESS_OBJ_MAGIC || l->kind != 2 || l->rc <= 0) {
                stress_bad_magic++;
            } else {
                stress_fires++;
            }
            pthread_mutex_unlock(&mock_stress_mu);
        }
        return NULL;
    }
    if (mock_msgsend_n < MOCK_MAX_MSGSEND_LOG) {
        mock_msgsend_log[mock_msgsend_n].target = target;
        mock_msgsend_log[mock_msgsend_n].sel = sel;
        mock_msgsend_log[mock_msgsend_n].arg = arg;
        mock_msgsend_n++;
    }
    if (target == mock_target_obj && sel == mock_fire_sel) {
        mock_target_fires++;
        mock_target_last_link = arg;
        if (mock_on_fire) mock_on_fire(arg);
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Mock clocks                                                          */
/* ------------------------------------------------------------------ */

static int64_t mock_mono_ns = 1000000000LL;
static uint64_t mock_mach_ticks;
static uint32_t mock_tb_numer = 1;
static uint32_t mock_tb_denom = 1;
/* When set, mach ticks are derived from mono ns at 24 MHz instead
 * of being equal to mono ns (exercises the timebase conversion). */
static int mock_tb_24mhz;

static int64_t mock_clock_mono_ns(void) { return mock_mono_ns; }

static uint64_t mock_mach_absolute_time(void) {
    if (mock_tb_24mhz) return (uint64_t)(mock_mono_ns * 24 / 1000);
    return mock_mach_ticks;
}

static void mock_mach_timebase(uint32_t *numer, uint32_t *denom) {
    if (numer) *numer = mock_tb_numer;
    if (denom) *denom = mock_tb_denom;
}

static const char *mock_getenv_result;
static int mock_any_mode_env;
static const char *mock_getenv_fn(const char *name) {
    if (mock_any_mode_env && streq(name, "IOSWINE_CADISPLAYLINK_ANY_MODE")) return "1";
    if (mock_screen_test && streq(name, "IOSWINE_SCREEN")) return "1000x1875@2.5";
    if (mock_screen_test && streq(name, "IOSWINE_FAKEBOARD")) return "1";
    return mock_getenv_result;
}

static char mock_log_buf[8192];
static size_t mock_log_len;
static void mock_log_fn(const char *msg, size_t len) {
    size_t room;
    if (!msg || len == 0 || mock_stress_mode) return;
    room = sizeof(mock_log_buf) - mock_log_len - 1;
    if (len > room) len = room;
    memcpy(mock_log_buf + mock_log_len, msg, len);
    mock_log_len += len;
    mock_log_buf[mock_log_len] = '\0';
}

/* ------------------------------------------------------------------ */
/* Mock dlsym                                                           */
/* ------------------------------------------------------------------ */

static const char *mock_missing_symbol;

/* Minimal libxpc/FBS decoder boundary. The primary initializer must receive
 * a configuration, including its identity and calculated metrics, even if
 * mainScreen is first requested before the workspace handshake. */
typedef struct screen_wire {
    struct screen_wire *mode, *identity, *bounds, *native;
    const char *unique_id;
    double numbers[4], scale_override;
    unsigned n;
    uint64_t scale, width, height;
} screen_wire;

static pthread_barrier_t decode_barrier;
static void *screen_dict(const char *const *keys, const void **values, size_t count) {
    (void)keys; (void)values; (void)count;
    return calloc(1, sizeof(screen_wire));
}
static void *screen_array(void *values, size_t count) { return screen_dict(NULL, values, count); }
static void screen_append(void *ap, size_t i, double v) {
    screen_wire *a = (screen_wire *)ap;
    assert(i == (size_t)-1 && a->n < 4);
    a->numbers[a->n++] = v;
}
static void screen_value(void *dp, const char *key, void *vp) {
    screen_wire *d = (screen_wire *)dp;
    screen_wire *value = (screen_wire *)vp;
    if (streq(key, "identity")) d->identity = value;
    if (streq(key, "currentMode")) d->mode = value;
    if (streq(key, "bounds")) d->bounds = value;
    if (streq(key, "nativeBounds")) d->native = value;
}
static void screen_u64(void *dp, const char *key, uint64_t v) {
    screen_wire *d = (screen_wire *)dp;
    if (streq(key, "width")) d->width = v;
    if (streq(key, "height")) d->height = v;
    if (streq(key, "preferredScale")) d->scale = v;
}
static void screen_double(void *dp, const char *key, double v) {
    screen_wire *d = (screen_wire *)dp;
    if (streq(key, "scaleOverride")) d->scale_override = v;
}
static void screen_string(void *dp, const char *key, const char *s) {
    screen_wire *d = (screen_wire *)dp;
    if (streq(key, "uniqueID")) d->unique_id = s;
}
static void screen_i64(void *d, const char *k, int64_t v) { (void)d; (void)k; (void)v; }
static void screen_bool(void *d, const char *k, int v) { (void)d; (void)k; (void)v; }
static int screen_single_decoder; /* no second thread waits at the barrier */
static void *screen_updates[8], *screen_update_cfgs[8];
static unsigned screen_update_n;
static void *screen_msg(void *self, void *selp, void *rootp) {
    const char *selector = (const char *)selp;
    screen_wire *root = (screen_wire *)rootp;
    if (streq(selector, "_updateDisplayConfiguration:")) {
        assert(screen_update_n < 8);
        screen_updates[screen_update_n] = self;
        screen_update_cfgs[screen_update_n++] = rootp;
        return NULL;
    }
    assert(self == &mock_fbs_class);
    if (streq(selector, "alloc")) return self;
    assert(streq(selector, "initWithXPCDictionary:"));
    assert(root->identity && streq(root->identity->unique_id, "MainDisplay"));
    assert(root->mode && root->mode->width == 1000 && root->mode->height == 1875);
    assert(root->mode->scale == 2 && root->mode->scale_override == 2.5);
    assert(root->bounds->numbers[2] == 400 && root->bounds->numbers[3] == 750);
    assert(root->native->numbers[2] == 1000 && root->native->numbers[3] == 1875);
    if (!screen_single_decoder)
        pthread_barrier_wait(&decode_barrier); /* both callers have an owned configuration */
    unsigned index = __atomic_fetch_add(&mock_decoded_count, 1, __ATOMIC_RELAXED);
    assert(index < 2);
    return &mock_decoded_configs[index];
}

/* Mock CoreFoundation run-loop sources. */
typedef struct {
    long version;
    void *info;
    void *r[7];
    void (*perform)(void *);
} mock_cf_ctx_t;
typedef struct {
    mock_cf_ctx_t ctx;
    int signalled, invalidated, rc;
    void *rl;
    void *modes[8];
    unsigned mode_n;
} mock_cf_src_t;
static mock_cf_src_t mock_cf_srcs[16];
static unsigned mock_cf_src_n;
static int mock_cf_rl_rc, mock_cf_wakeups, mock_cf_removes;
static void *mock_cf_wake_rl;
static void *mock_cf_add_mode;
static void *mock_cf_last_remove_mode;
static int mock_cf_equal_enabled;

static unsigned char mock_cf_equal(const void *a, const void *b) {
    if (a == b) return 1;
    if (!a || !b) return 0;
    return strcmp((const char *)a, (const char *)b) == 0 ? 1 : 0;
}

static int mock_cf_mode_eq(const void *a, const void *b) {
    if (a == b) return 1;
    if (mock_cf_equal_enabled && a && b) return mock_cf_equal(a, b);
    return 0;
}

static void *mock_cf_source_create(void *alloc, long order, mock_cf_ctx_t *ctx) {
    (void)alloc; (void)order;
    if (mock_stress_mode) {
        stress_cf_src_t *s = (stress_cf_src_t *)calloc(1, sizeof(*s));
        assert(s != NULL);
        s->version = ctx->version;
        s->info = ctx->info;
        s->perform = ctx->perform;
        s->rc = 1;
        pthread_mutex_lock(&mock_stress_mu);
        stress_cf_live_srcs++;
        pthread_mutex_unlock(&mock_stress_mu);
        return s;
    }
    if (mock_cf_src_n >= 16) return NULL;
    mock_cf_src_t *s = &mock_cf_srcs[mock_cf_src_n++];
    memset(s, 0, sizeof(*s));
    s->ctx = *ctx;
    s->rc = 1;
    return s;
}
static void mock_cf_add_source(void *rl, void *src, void *mode) {
    if (mock_stress_mode) {
        stress_cf_src_t *s = (stress_cf_src_t *)src;
        pthread_mutex_lock(&mock_stress_mu);
        assert(!s->invalidated && s->rc > 0);
        s->rl = rl;
        int found = 0;
        for (unsigned i = 0; i < s->mode_n; i++) {
            if (s->modes[i] == mode) { found = 1; break; }
        }
        if (!found && s->mode_n < 8) s->modes[s->mode_n++] = mode;
        if (!s->in_list && stress_cf_list_n < STRESS_MAX_CF_LIST) {
            s->rc++; /* run loop retains added source until removed */
            s->in_list = 1;
            stress_cf_list[stress_cf_list_n++] = s;
        }
        pthread_mutex_unlock(&mock_stress_mu);
        return;
    }
    mock_cf_src_t *s = (mock_cf_src_t *)src;
    CHECK(s->rl == NULL || s->rl == rl);
    s->rl = rl;
    int found = 0;
    for (unsigned i = 0; i < s->mode_n; i++) {
        if (mock_cf_mode_eq(s->modes[i], mode)) { found = 1; break; }
    }
    if (!found && s->mode_n < 8) s->modes[s->mode_n++] = mode;
    mock_cf_add_mode = mode;
}
static void mock_cf_remove_source(void *rl, void *src, void *mode) {
    if (mock_stress_mode) {
        stress_cf_src_t *s = (stress_cf_src_t *)src;
        int do_free = 0;
        pthread_mutex_lock(&mock_stress_mu);
        assert(s->rl == rl && s->rc > 0);
        for (unsigned i = 0; i < s->mode_n; i++) {
            if (s->modes[i] == mode) {
                for (unsigned j = i + 1; j < s->mode_n; j++) s->modes[j - 1] = s->modes[j];
                s->mode_n--;
                break;
            }
        }
        if (s->mode_n == 0) {
            s->rl = NULL;
            if (s->in_list) {
                for (unsigned i = 0; i < stress_cf_list_n; i++) {
                    if (stress_cf_list[i] == s) {
                        stress_cf_list[i] = stress_cf_list[--stress_cf_list_n];
                        break;
                    }
                }
                s->in_list = 0;
                s->rc--;
                if (s->rc == 0) {
                    stress_cf_live_srcs--;
                    do_free = 1;
                }
            }
        }
        pthread_mutex_unlock(&mock_stress_mu);
        if (do_free) free(s);
        return;
    }
    mock_cf_src_t *s = (mock_cf_src_t *)src;
    CHECK(s->rl == rl);
    int found = 0;
    for (unsigned i = 0; i < s->mode_n; i++) {
        if (mock_cf_mode_eq(s->modes[i], mode)) {
            for (unsigned j = i + 1; j < s->mode_n; j++) s->modes[j - 1] = s->modes[j];
            s->mode_n--;
            found = 1;
            break;
        }
    }
    CHECK(found == 1);
    if (s->mode_n == 0) s->rl = NULL;
    mock_cf_last_remove_mode = mode;
    mock_cf_removes++;
}
static void mock_cf_signal(void *src) {
    if (mock_stress_mode) {
        stress_cf_src_t *s = (stress_cf_src_t *)src;
        pthread_mutex_lock(&mock_stress_mu);
        assert(s->rc > 0);
        s->signalled = 1;
        pthread_mutex_unlock(&mock_stress_mu);
        return;
    }
    ((mock_cf_src_t *)src)->signalled = 1;
}
static void mock_cf_invalidate(void *src) {
    if (mock_stress_mode) {
        stress_cf_src_t *s = (stress_cf_src_t *)src;
        pthread_mutex_lock(&mock_stress_mu);
        assert(s->rc > 0);
        s->invalidated = 1;
        pthread_mutex_unlock(&mock_stress_mu);
        return;
    }
    ((mock_cf_src_t *)src)->invalidated = 1;
}
static void mock_cf_wakeup(void *rl) {
    if (mock_stress_mode) {
        assert(rl == &mock_js_cfrl);
        return;
    }
    mock_cf_wakeups++;
    mock_cf_wake_rl = rl;
}
static void *mock_cf_retain(void *o) {
    if (mock_stress_mode) {
        pthread_mutex_lock(&mock_stress_mu);
        if (o == &mock_js_cfrl) stress_cf_rl_rc++;
        else {
            stress_cf_src_t *s = (stress_cf_src_t *)o;
            assert(s->rc > 0);
            s->rc++;
        }
        pthread_mutex_unlock(&mock_stress_mu);
        return o;
    }
    if (o == &mock_js_cfrl) mock_cf_rl_rc++;
    else ((mock_cf_src_t *)o)->rc++;
    return o;
}
/* Main run loop mode as CFRunLoopCopyCurrentMode reports it (NULL: not running). */
static char mock_main_cfrl;
static void *mock_current_mode;
static int mock_mode_gate, mock_mode_copies;
static void *mock_cf_get_main(void) { return &mock_main_cfrl; }
static void *mock_cf_copy_current_mode(void *rl) {
    CHECK(rl == &mock_main_cfrl);
    if (mock_current_mode) mock_mode_copies++;
    return mock_current_mode;
}
static void mock_cf_release(void *o) {
    if (mock_current_mode && o == mock_current_mode) { mock_mode_copies--; return; }
    if (mock_stress_mode) {
        int do_free = 0;
        pthread_mutex_lock(&mock_stress_mu);
        if (o == &mock_js_cfrl) {
            stress_cf_rl_rc--;
        } else {
            stress_cf_src_t *s = (stress_cf_src_t *)o;
            assert(s->rc > 0);
            s->rc--;
            if (s->rc == 0) {
                stress_cf_live_srcs--;
                do_free = 1;
            }
        }
        pthread_mutex_unlock(&mock_stress_mu);
        if (do_free) free(o);
        return;
    }
    if (o == &mock_js_cfrl) { mock_cf_rl_rc--; return; }
    ((mock_cf_src_t *)o)->rc--;
}
/* One turn of the JS thread's CFRunLoop in a specific mode (NULL = any mode). */
static unsigned mock_run_js_loop_mode(void *mode) {
    unsigned n = 0;
    for (unsigned i = 0; i < mock_cf_src_n; i++) {
        mock_cf_src_t *s = &mock_cf_srcs[i];
        if (s->rl != &mock_js_cfrl || !s->signalled || s->invalidated) continue;
        if (mode != NULL) {
            int in_mode = 0;
            for (unsigned m = 0; m < s->mode_n; m++) {
                if (mock_cf_mode_eq(s->modes[m], mode)) { in_mode = 1; break; }
            }
            if (!in_mode) continue;
        }
        s->signalled = 0;
        s->ctx.perform(s->ctx.info);
        n++;
    }
    return n;
}
static unsigned mock_run_js_loop(void) {
    return mock_run_js_loop_mode(NULL);
}

/* Mock FBSDisplayMonitor originals. */
static int mock_fbs_orig_init_calls;
static void *mock_fbs_orig_cfg_ret, *mock_fbs_orig_ident_ret, *mock_fbs_orig_conn_ret, *mock_fbs_orig_for_ret;
static void *mock_fbs_real_init(void *self, void *sel, void *o, void *t) {
    (void)sel; (void)o; (void)t;
    mock_fbs_orig_init_calls++;
    return self;
}
static void *mock_fbs_real_cfg(void *self, void *sel) { (void)self; (void)sel; return mock_fbs_orig_cfg_ret; }
static void *mock_fbs_real_ident(void *self, void *sel) { (void)self; (void)sel; return mock_fbs_orig_ident_ret; }
static void *mock_fbs_real_conn(void *self, void *sel) { (void)self; (void)sel; return mock_fbs_orig_conn_ret; }
static void *mock_fbs_real_for(void *self, void *sel, void *i) { (void)self; (void)sel; (void)i; return mock_fbs_orig_for_ret; }
static int mock_nsobject_init_calls;
static void *mock_nsobject_init(void *self, void *sel) { (void)sel; mock_nsobject_init_calls++; return self; }

static void *mock_fbs_send(void *target, const char *sel, void *arg, int *handled) {
    *handled = 1;
    if (mock_cf_enabled) {
        if (target == &mock_nsrunloop_class && streq(sel, "mainRunLoop")) return &mock_main_rl_obj;
        if (target == &mock_js_rl_obj && streq(sel, "getCFRunLoop")) return &mock_js_cfrl;
    }
    if (mock_fbs_test) {
        if (target == &mock_fbs_class && streq(sel, "alloc")) return target;
        if (target == &mock_fbs_class && streq(sel, "initWithXPCDictionary:")) return &mock_cfg_obj;
        if (target == &mock_cfg_obj && streq(sel, "identity")) return &mock_ident_obj;
        if (target == &mock_cadisplay_class && streq(sel, "displays")) return &mock_displays_arr;
        if (target == &mock_displays_arr && streq(sel, "count")) return (void *)(uintptr_t)mock_display_count;
        if (target == &mock_set_obj && streq(sel, "count")) return (void *)1;
        if (target == &mock_orig_set_obj && streq(sel, "count")) return (void *)2;
        if (target == &mock_nsset_class && streq(sel, "setWithObject:")) { mock_set_arg = arg; return &mock_set_obj; }
        if (streq(sel, "isEqual:")) return (void *)(uintptr_t)(target == arg);
        if (streq(sel, "mainIdentity")) {
            mock_method_t *m = (mock_method_t *)mock_class_getInstanceMethod(&mock_monitor_class, mock_sel_register(sel));
            return ((void *(*)(void *, void *))m->imp)(target, (void *)m->sel);
        }
    }
    *handled = 0;
    return NULL;
}

static void *mock_dlsym(const char *name) {
    if (!name) return NULL;
    if (mock_missing_symbol && streq(name, mock_missing_symbol)) return NULL;
    if (mock_cf_enabled) {
        if (streq(name, "CFRunLoopSourceCreate")) return (void *)mock_cf_source_create;
        if (streq(name, "CFRunLoopAddSource")) return (void *)mock_cf_add_source;
        if (streq(name, "CFRunLoopRemoveSource")) return (void *)mock_cf_remove_source;
        if (streq(name, "CFRunLoopSourceSignal")) return (void *)mock_cf_signal;
        if (streq(name, "CFRunLoopSourceInvalidate")) return (void *)mock_cf_invalidate;
        if (streq(name, "CFRunLoopWakeUp")) return (void *)mock_cf_wakeup;
        if (streq(name, "CFRetain")) return (void *)mock_cf_retain;
        if (streq(name, "CFRelease")) return (void *)mock_cf_release;
        if (mock_cf_equal_enabled && streq(name, "CFEqual")) return (void *)mock_cf_equal;
        if (streq(name, "kCFRunLoopCommonModes")) return (void *)&mock_common_modes;
        if (mock_mode_gate && streq(name, "CFRunLoopGetMain")) return (void *)mock_cf_get_main;
        if (mock_mode_gate && streq(name, "CFRunLoopCopyCurrentMode")) return (void *)mock_cf_copy_current_mode;
    }
    if (mock_fbs_test) {
        if (streq(name, "xpc_dictionary_create")) return (void *)screen_dict;
        if (streq(name, "xpc_dictionary_set_value")) return (void *)screen_value;
        if (streq(name, "xpc_dictionary_set_int64")) return (void *)screen_i64;
        if (streq(name, "xpc_dictionary_set_uint64")) return (void *)screen_u64;
        if (streq(name, "xpc_dictionary_set_bool")) return (void *)screen_bool;
        if (streq(name, "xpc_dictionary_set_double")) return (void *)screen_double;
        if (streq(name, "xpc_dictionary_set_string")) return (void *)screen_string;
        if (streq(name, "xpc_array_create")) return (void *)screen_array;
        if (streq(name, "xpc_array_set_double")) return (void *)screen_append;
        if (streq(name, "xpc_release")) return (void *)free;
    }
    if (mock_screen_test) {
        if (streq(name, "objc_msgSend")) return (void *)screen_msg;
        if (streq(name, "xpc_dictionary_create")) return (void *)screen_dict;
        if (streq(name, "xpc_dictionary_set_value")) return (void *)screen_value;
        if (streq(name, "xpc_dictionary_set_int64")) return (void *)screen_i64;
        if (streq(name, "xpc_dictionary_set_uint64")) return (void *)screen_u64;
        if (streq(name, "xpc_dictionary_set_bool")) return (void *)screen_bool;
        if (streq(name, "xpc_dictionary_set_double")) return (void *)screen_double;
        if (streq(name, "xpc_dictionary_set_string")) return (void *)screen_string;
        if (streq(name, "xpc_array_create")) return (void *)screen_array;
        if (streq(name, "xpc_array_set_double")) return (void *)screen_append;
        if (streq(name, "xpc_release")) return (void *)free;
    }
    if (streq(name, "objc_getClass")) return (void *)mock_objc_getClass;
    if (streq(name, "sel_registerName")) return (void *)mock_sel_register;
    if (streq(name, "sel_getName")) return (void *)mock_sel_name;
    if (streq(name, "class_getClassMethod")) return (void *)mock_class_getClassMethod;
    if (streq(name, "class_getInstanceMethod")) return (void *)mock_class_getInstanceMethod;
    if (streq(name, "method_setImplementation")) return (void *)mock_method_setImplementation;
    if (streq(name, "method_getImplementation")) return (void *)mock_method_getImplementation;
    if (streq(name, "class_createInstance")) return (void *)mock_class_createInstance;
    if (streq(name, "objc_msgSend")) return (void *)mock_msgsend;
    if (streq(name, "objc_retain")) return (void *)mock_retain;
    if (streq(name, "objc_release")) return (void *)mock_release;
    if (mock_mrc_test && streq(name, "objc_autorelease")) return (void *)mock_autorelease;
    if (streq(name, "dispatch_get_main_queue")) return (void *)mock_dispatch_get_main_queue;
    if (streq(name, "dispatch_async_f")) return (void *)mock_dispatch_async_f;
    return NULL;
}

/* ------------------------------------------------------------------ */
/* The mock "real" CADisplayLink factory: the +84 dereference model    */
/* ------------------------------------------------------------------ */

typedef struct {
    void *internal; /* CA::Display*: NULL on this runtime */
} mock_display_t;

static int mock_real_faulted;

static void *mock_real_factory_display(void *cls, void *sel, void *display,
                                       void *target, void *selector) {
    mock_display_t *d = (mock_display_t *)display;
    void *internal = d ? d->internal : NULL;
    (void)cls;
    (void)sel;
    (void)target;
    (void)selector;
    /* QuartzCore 26.6.2 displayLinkWithDisplay:target:selector:
     * +84 loads display->_display and dereferences it. On device
     * that is the SIGSEGV (x8=0); here it is recorded. */
    if (!internal) {
        mock_real_faulted = 1;
        return NULL;
    }
    return mock_alloc_object();
}

static void *mock_real_factory(void *cls, void *sel, void *target, void *selector) {
    (void)cls;
    (void)sel;
    (void)target;
    (void)selector;
    /* The public entry funnels into the private one with
     * [CADisplay mainDisplay]; on this runtime that display has a
     * NULL backing, so it faults the same way. */
    return mock_real_factory_display(cls, sel, NULL, target, selector);
}

static double mock_real_timestamp(void *self, void *sel) { (void)self; (void)sel; return 0.0; }
static double mock_real_duration(void *self, void *sel) { (void)self; (void)sel; return 0.0; }
static double mock_real_target_timestamp(void *self, void *sel) { (void)self; (void)sel; return 0.0; }
static int mock_real_is_paused(void *self, void *sel) { (void)self; (void)sel; return 1; }
static void mock_real_set_paused(void *self, void *sel, int p) { (void)self; (void)sel; (void)p; }
static long mock_real_fps(void *self, void *sel) { (void)self; (void)sel; return 0; }
static void mock_real_set_fps(void *self, void *sel, long f) { (void)self; (void)sel; (void)f; }
static long mock_real_max_fps(void *self, void *sel) { (void)self; (void)sel; return 60; }
static void *mock_real_init(void *self, void *sel) { (void)sel; return self; }
static void mock_real_add(void *self, void *sel, void *rl, void *m) { (void)self; (void)sel; (void)rl; (void)m; }
static void mock_real_remove(void *self, void *sel, void *rl, void *m) { (void)self; (void)sel; (void)rl; (void)m; }
static void mock_real_invalidate(void *self, void *sel) { (void)self; (void)sel; }
static ca_frame_rate_range_t mock_real_range(void *self, void *sel) {
    ca_frame_rate_range_t r;
    (void)self;
    (void)sel;
    r.minimum = 30.0f;
    r.maximum = 60.0f;
    r.preferred = 60.0f;
    return r;
}
static void mock_real_set_range(void *self, void *sel, ca_frame_rate_range_t r) {
    (void)self;
    (void)sel;
    (void)r;
}

static void *mock_real_display(void *self, void *sel) { (void)self; (void)sel; return (void *)0x1; }
static double mock_real_max_refresh(void *self, void *sel) { (void)self; (void)sel; return 0.0; }

/* Pre-register the mock "real" methods on the fake class, so the
 * install has something to replace and the test can prove the
 * replacement happened. */
static void mock_register_real_methods(void) {
    memset(&mock_dl_class, 0, sizeof(mock_dl_class));
    mock_dl_class.name = "CADisplayLink";
    memset(&mock_nsobject_class, 0, sizeof(mock_nsobject_class));
    mock_nsobject_class.name = "NSObject";
    mock_class_add(&mock_nsobject_class, "dealloc", (void *)mock_orig_dealloc, 0);
    mock_class_add(&mock_dl_class, "displayLinkWithDisplay:target:selector:",
                   (void *)mock_real_factory_display, 1);
    mock_class_add(&mock_dl_class, "displayLinkWithTarget:selector:",
                   (void *)mock_real_factory, 1);
    mock_class_add(&mock_dl_class, "init", (void *)mock_real_init, 0);
    mock_class_add(&mock_dl_class, "addToRunLoop:forMode:", (void *)mock_real_add, 0);
    mock_class_add(&mock_dl_class, "removeFromRunLoop:forMode:", (void *)mock_real_remove, 0);
    mock_class_add(&mock_dl_class, "invalidate", (void *)mock_real_invalidate, 0);
    mock_class_add(&mock_dl_class, "dealloc", (void *)mock_orig_dealloc, 0);
    mock_class_add(&mock_dl_class, "timestamp", (void *)mock_real_timestamp, 0);
    mock_class_add(&mock_dl_class, "duration", (void *)mock_real_duration, 0);
    mock_class_add(&mock_dl_class, "targetTimestamp", (void *)mock_real_target_timestamp, 0);
    mock_class_add(&mock_dl_class, "isPaused", (void *)mock_real_is_paused, 0);
    mock_class_add(&mock_dl_class, "setPaused:", (void *)mock_real_set_paused, 0);
    mock_class_add(&mock_dl_class, "preferredFramesPerSecond", (void *)mock_real_fps, 0);
    mock_class_add(&mock_dl_class, "setPreferredFramesPerSecond:", (void *)mock_real_set_fps, 0);
    mock_class_add(&mock_dl_class, "maximumFramesPerSecond", (void *)mock_real_max_fps, 0);
    mock_class_add(&mock_dl_class, "maximumRefreshRate", (void *)mock_real_max_refresh, 0);
    mock_class_add(&mock_dl_class, "display", (void *)mock_real_display, 0);
    mock_class_add(&mock_dl_class, "preferredFrameRateRange", (void *)mock_real_range, 0);
    mock_class_add(&mock_dl_class, "setPreferredFrameRateRange:", (void *)mock_real_set_range, 0);
}

/* ------------------------------------------------------------------ */
/* Test setup                                                           */
/* ------------------------------------------------------------------ */

typedef void *(*factory_display_fn)(void *, void *, void *, void *, void *);
typedef void *(*factory_fn)(void *, void *, void *, void *);
typedef void *(*init_fn)(void *, void *);
typedef void (*add_fn)(void *, void *, void *, void *);
typedef void (*invalidate_fn)(void *, void *);
typedef double (*double_getter_fn)(void *, void *);
typedef int (*int_getter_fn)(void *, void *);
typedef void (*set_paused_fn)(void *, void *, int);
typedef long (*long_getter_fn)(void *, void *);
typedef void (*set_fps_fn)(void *, void *, long);
typedef ca_frame_rate_range_t (*range_getter_fn)(void *, void *);
typedef void (*set_range_fn)(void *, void *, ca_frame_rate_range_t);

static cdl_ops_t g_ops;

static void test_setup(void) {
    cadisplay_shutdown();
    CHECK_EQ_LL(mock_retains, 0);
    CHECK_EQ_LL(mock_link_retains, 0);
    mock_on_fire = NULL;
    mock_sel_n = 0;
    mock_object_n = 0;
    mock_arp_n = 0;
    mock_orig_dealloc_calls = 0;
    mock_mrc_test = 0;
    mock_cf_equal_enabled = 0;
    mock_mode_gate = 0;
    mock_current_mode = NULL;
    mock_mode_copies = 0;
    mock_stress_mode = 0;
    mock_pending_n = 0;
    mock_msgsend_n = 0;
    mock_target_fires = 0;
    mock_target_last_link = NULL;
    mock_real_faulted = 0;
    mock_mono_ns = 1000000000LL;
    mock_mach_ticks = 1000000000ULL;
    mock_tb_numer = 1;
    mock_tb_denom = 1;
    mock_tb_24mhz = 0;
    mock_missing_symbol = NULL;
    mock_getenv_result = NULL;
    mock_log_len = 0;
    mock_log_buf[0] = '\0';
    mock_target_obj = mock_alloc_object();
    mock_fire_sel = mock_sel_register("displayLinkDidFire:");
    memset(&g_ops, 0, sizeof(g_ops));
    g_ops.dlsym_fn = mock_dlsym;
    g_ops.clock_mono_ns_fn = mock_clock_mono_ns;
    g_ops.mach_ticks_fn = mock_mach_absolute_time;
    g_ops.mach_timebase_fn = mock_mach_timebase;
    g_ops.getenv_fn = mock_getenv_fn;
    g_ops.log_fn = mock_log_fn;
    mock_register_real_methods();
    cadisplay_link_test_configure(&g_ops);
}

/* Advance the mock clocks by one 60 Hz frame and run one vsync tick. */
static void tick_once(void) {
    mock_mono_ns += 16666667LL;
    mock_mach_ticks = (uint64_t)mock_mono_ns;
    lsk_cadisplay_vsync_tick((uint64_t)mock_mono_ns);
}

static void *make_link(void) {
    factory_display_fn factory;
    factory = (factory_display_fn)cadisplay_link_test_imp(
        "displayLinkWithDisplay:target:selector:", 1);
    if (!factory) return NULL;
    return factory(NULL, NULL, NULL, mock_target_obj, mock_fire_sel);
}

/* ------------------------------------------------------------------ */
/* (a) Main display geometry                                            */
/* ------------------------------------------------------------------ */

static void test_has_display(void) {
    cadisplay_info_t info;
    test_setup();
    CHECK_EQ_LL(lsk_cadisplay_has_display(), 0);
    CHECK(cadisplay_init(1440, 3200, 4) == 0);
    CHECK_EQ_LL(lsk_cadisplay_has_display(), 1);
    CHECK(cadisplay_info(&info) == 0);
    CHECK_EQ_LL(info.width, 1440);
    CHECK_EQ_LL(info.height, 3200);
    CHECK_EQ_LL(info.scale, 4);
    CHECK_EQ_LL(info.width / info.scale, 360);
    CHECK_EQ_LL(info.height / info.scale, 800);
    CHECK_EQ_LL(info.refresh_hz, 60);
    cadisplay_shutdown();
    CHECK_EQ_LL(lsk_cadisplay_has_display(), 0);
}

/* ------------------------------------------------------------------ */
/* (c) The fault model: the real factory faults on a nil display        */
/* ------------------------------------------------------------------ */

static void test_real_factory_faults(void) {
    mock_display_t nil_internal;
    mock_display_t healthy;
    void *link;
    test_setup();
    nil_internal.internal = NULL;
    healthy.internal = (void *)0x1234;
    mock_real_faulted = 0;
    link = mock_real_factory_display(NULL, NULL, NULL, mock_target_obj, mock_fire_sel);
    CHECK(link == NULL);
    CHECK_EQ_LL(mock_real_faulted, 1);
    mock_real_faulted = 0;
    link = mock_real_factory_display(NULL, NULL, &nil_internal, mock_target_obj, mock_fire_sel);
    CHECK(link == NULL);
    CHECK_EQ_LL(mock_real_faulted, 1);
    mock_real_faulted = 0;
    link = mock_real_factory_display(NULL, NULL, &healthy, mock_target_obj, mock_fire_sel);
    CHECK(link != NULL);
    CHECK_EQ_LL(mock_real_faulted, 0);
}

/* ------------------------------------------------------------------ */
/* Install + factory through the hooks                                  */
/* ------------------------------------------------------------------ */

static void test_install_and_factory(void) {
    cadisplay_link_stats_t st;
    void *imp;
    factory_display_fn factory;
    factory_fn pub_factory;
    init_fn init_imp;
    void *link_nil, *link_ok, *link_pub, *raw, *inited;
    mock_display_t healthy;
    test_setup();
    CHECK_EQ_LL(cadisplay_link_install_hooks(), 0);
    imp = cadisplay_link_test_imp("displayLinkWithDisplay:target:selector:", 1);
    CHECK(imp != NULL);
    CHECK(imp != (void *)mock_real_factory_display);
    imp = cadisplay_link_test_imp("displayLinkWithTarget:selector:", 1);
    CHECK(imp != NULL);
    CHECK(imp != (void *)mock_real_factory);
    imp = cadisplay_link_test_imp("timestamp", 0);
    CHECK(imp != NULL);
    CHECK(imp != (void *)mock_real_timestamp);
    imp = cadisplay_link_test_imp("noSuchMethod:", 0);
    CHECK(imp == NULL);
    CHECK_EQ_LL(cadisplay_link_install_hooks(), 0);
    healthy.internal = (void *)0x1234;
    factory = (factory_display_fn)cadisplay_link_test_imp(
        "displayLinkWithDisplay:target:selector:", 1);
    CHECK(factory != NULL);
    link_nil = factory(NULL, NULL, NULL, mock_target_obj, mock_fire_sel);
    CHECK(link_nil != NULL);
    link_ok = factory(NULL, NULL, &healthy, mock_target_obj, mock_fire_sel);
    CHECK(link_ok != NULL);
    CHECK(link_nil != link_ok);
    pub_factory = (factory_fn)cadisplay_link_test_imp("displayLinkWithTarget:selector:", 1);
    CHECK(pub_factory != NULL);
    link_pub = pub_factory(NULL, NULL, mock_target_obj, mock_fire_sel);
    CHECK(link_pub != NULL);
    CHECK(link_pub != link_nil);
    CHECK(cadisplay_link_stats(&st) == 0);
    CHECK_EQ_LL(st.links_created, 3);
    CHECK_EQ_LL(st.links_live, 3);
    CHECK_EQ_LL(st.faults_avoided, 2);
    /* init returns self without registering a link. */
    init_imp = (init_fn)cadisplay_link_test_imp("init", 0);
    CHECK(init_imp != NULL);
    raw = mock_alloc_object();
    CHECK(raw != NULL);
    inited = init_imp(raw, NULL);
    CHECK(inited == raw);
    CHECK(cadisplay_link_stats(&st) == 0);
    CHECK_EQ_LL(st.links_created, 3);
}

/* ------------------------------------------------------------------ */
/* (b) Firing: N ticks, N callbacks, monotonic timestamps               */
/* ------------------------------------------------------------------ */

static void test_firing(void) {
    factory_display_fn factory;
    add_fn add;
    double_getter_fn ts_get, dur_get, target_ts_get;
    cadisplay_link_stats_t st;
    void *link;
    double ts[5];
    double prev_ts;
    int i;
    test_setup();
    CHECK_EQ_LL(cadisplay_link_install_hooks(), 0);
    factory = (factory_display_fn)cadisplay_link_test_imp(
        "displayLinkWithDisplay:target:selector:", 1);
    link = factory(NULL, NULL, NULL, mock_target_obj, mock_fire_sel);
    CHECK(link != NULL);
    /* Not added to a runloop: no fire. */
    tick_once();
    CHECK_EQ_LL(mock_pump_main_queue(), 0);
    CHECK_EQ_LL(mock_target_fires, 0);
    add = (add_fn)cadisplay_link_test_imp("addToRunLoop:forMode:", 0);
    CHECK(add != NULL);
    add(link, NULL, NULL, NULL);
    ts_get = (double_getter_fn)cadisplay_link_test_imp("timestamp", 0);
    target_ts_get = (double_getter_fn)cadisplay_link_test_imp("targetTimestamp", 0);
    dur_get = (double_getter_fn)cadisplay_link_test_imp("duration", 0);
    CHECK(ts_get != NULL);
    CHECK(target_ts_get != NULL);
    CHECK(dur_get != NULL);
    prev_ts = 0.0;
    for (i = 0; i < 5; i++) {
        tick_once();
        CHECK_EQ_LL(mock_pump_main_queue(), 1);
        ts[i] = ts_get(link, NULL);
        CHECK(ts[i] > prev_ts);
        prev_ts = ts[i];
        if (i > 0) CHECK_NEAR_DBL(ts[i] - ts[i - 1], 0.016666667, 1e-6);
        CHECK_NEAR_DBL(target_ts_get(link, NULL) - ts[i], 0.016666667, 1e-6);
    }
    CHECK_EQ_LL(mock_target_fires, 5);
    CHECK(mock_target_last_link == link);
    CHECK_NEAR_DBL(dur_get(link, NULL), 1.0 / 60.0, 1e-9);
    CHECK(ts[0] > 1.0);
    CHECK(ts[4] < 1.2);
    CHECK_EQ_LL(mock_msgsend_n, 5);
    for (i = 0; i < 5; i++) {
        CHECK(mock_msgsend_log[i].target == mock_target_obj);
        CHECK(mock_msgsend_log[i].sel == mock_fire_sel);
        CHECK(mock_msgsend_log[i].arg == link);
    }
    CHECK(cadisplay_link_stats(&st) == 0);
    CHECK_EQ_LL(st.fired, 5);
    CHECK_EQ_LL(st.ticks, 6);
    CHECK_EQ_LL(st.dropped, 0);
}

/* ------------------------------------------------------------------ */
/* Rate, pause, invalidate, unknown objects                             */
/* ------------------------------------------------------------------ */

static void test_rate_pause_invalidate(void) {
    add_fn add;
    invalidate_fn inv;
    set_fps_fn set_fps;
    long_getter_fn get_fps;
    set_paused_fn set_paused;
    int_getter_fn is_paused;
    double_getter_fn ts_get;
    cadisplay_link_stats_t st;
    void *link;
    void *unknown;
    int i;
    test_setup();
    CHECK_EQ_LL(cadisplay_link_install_hooks(), 0);
    link = make_link();
    CHECK(link != NULL);
    add = (add_fn)cadisplay_link_test_imp("addToRunLoop:forMode:", 0);
    add(link, NULL, NULL, NULL);
    set_fps = (set_fps_fn)cadisplay_link_test_imp("setPreferredFramesPerSecond:", 0);
    get_fps = (long_getter_fn)cadisplay_link_test_imp("preferredFramesPerSecond", 0);
    CHECK(set_fps != NULL);
    CHECK(get_fps != NULL);
    set_fps(link, NULL, 30);
    CHECK_EQ_LL(get_fps(link, NULL), 30);
    for (i = 0; i < 4; i++) {
        tick_once();
        (void)mock_pump_main_queue();
    }
    CHECK_EQ_LL(mock_target_fires, 2);
    set_paused = (set_paused_fn)cadisplay_link_test_imp("setPaused:", 0);
    is_paused = (int_getter_fn)cadisplay_link_test_imp("isPaused", 0);
    CHECK(set_paused != NULL);
    CHECK(is_paused != NULL);
    set_paused(link, NULL, 1);
    CHECK_EQ_LL(is_paused(link, NULL), 1);
    for (i = 0; i < 2; i++) {
        tick_once();
        (void)mock_pump_main_queue();
    }
    CHECK_EQ_LL(mock_target_fires, 2);
    set_paused(link, NULL, 0);
    CHECK_EQ_LL(is_paused(link, NULL), 0);
    for (i = 0; i < 2; i++) {
        tick_once();
        (void)mock_pump_main_queue();
    }
    CHECK_EQ_LL(mock_target_fires, 3);
    inv = (invalidate_fn)cadisplay_link_test_imp("invalidate", 0);
    CHECK(inv != NULL);
    inv(link, NULL);
    for (i = 0; i < 2; i++) {
        tick_once();
        (void)mock_pump_main_queue();
    }
    CHECK_EQ_LL(mock_target_fires, 3);
    CHECK(cadisplay_link_stats(&st) == 0);
    CHECK_EQ_LL(st.links_live, 0);
    /* Unknown objects get safe defaults, never a crash. */
    unknown = mock_alloc_object();
    CHECK(unknown != NULL);
    ts_get = (double_getter_fn)cadisplay_link_test_imp("timestamp", 0);
    CHECK_NEAR_DBL(ts_get(unknown, NULL), 0.0, 0.0);
    CHECK_EQ_LL(is_paused(unknown, NULL), 1);
    add(unknown, NULL, NULL, NULL);
    tick_once();
    (void)mock_pump_main_queue();
    CHECK_EQ_LL(mock_target_fires, 3);
}

/* ------------------------------------------------------------------ */
/* Stale fire dropped on invalidate (generation guard)                  */
/* ------------------------------------------------------------------ */

static void test_stale_fire_dropped(void) {
    add_fn add;
    invalidate_fn inv;
    cadisplay_link_stats_t st;
    void *link, *link2;
    test_setup();
    CHECK_EQ_LL(cadisplay_link_install_hooks(), 0);
    link = make_link();
    CHECK(link != NULL);
    add = (add_fn)cadisplay_link_test_imp("addToRunLoop:forMode:", 0);
    add(link, NULL, NULL, NULL);
    tick_once();
    CHECK_EQ_LL(mock_pending_n, 1);
    inv = (invalidate_fn)cadisplay_link_test_imp("invalidate", 0);
    inv(link, NULL);
    CHECK_EQ_LL(mock_pump_main_queue(), 1);
    CHECK_EQ_LL(mock_target_fires, 0);
    CHECK(cadisplay_link_stats(&st) == 0);
    CHECK_EQ_LL(st.dropped, 1);
    /* Slot reuse fires the new link, not the old one. */
    link2 = make_link();
    CHECK(link2 != NULL);
    CHECK(link2 != link);
    add(link2, NULL, NULL, NULL);
    tick_once();
    CHECK_EQ_LL(mock_pump_main_queue(), 1);
    CHECK_EQ_LL(mock_target_fires, 1);
    CHECK(mock_target_last_link == link2);
}

/* ------------------------------------------------------------------ */
/* Table full, frame rate range, 24 MHz clock, install failures        */
/* ------------------------------------------------------------------ */

static void test_table_full(void) {
    cadisplay_link_stats_t st;
    factory_display_fn factory;
    void *link;
    int i;
    test_setup();
    CHECK_EQ_LL(cadisplay_link_install_hooks(), 0);
    factory = (factory_display_fn)cadisplay_link_test_imp(
        "displayLinkWithDisplay:target:selector:", 1);
    for (i = 0; i < (int)CADISPLAYLINK_MAX_LINKS; i++) {
        link = factory(NULL, NULL, NULL, mock_target_obj, mock_fire_sel);
        CHECK(link != NULL);
    }
    link = factory(NULL, NULL, NULL, mock_target_obj, mock_fire_sel);
    CHECK(link == NULL);
    CHECK(cadisplay_link_stats(&st) == 0);
    CHECK_EQ_LL(st.links_created, CADISPLAYLINK_MAX_LINKS);
    CHECK_EQ_LL(st.links_live, CADISPLAYLINK_MAX_LINKS);
}

static void test_frame_rate_range(void) {
    add_fn add;
    set_range_fn set_range;
    range_getter_fn get_range;
    long_getter_fn get_fps;
    ca_frame_rate_range_t set, got;
    void *link;
    int i;
    test_setup();
    CHECK_EQ_LL(cadisplay_link_install_hooks(), 0);
    link = make_link();
    CHECK(link != NULL);
    set_range = (set_range_fn)cadisplay_link_test_imp("setPreferredFrameRateRange:", 0);
    get_range = (range_getter_fn)cadisplay_link_test_imp("preferredFrameRateRange", 0);
    get_fps = (long_getter_fn)cadisplay_link_test_imp("preferredFramesPerSecond", 0);
    CHECK(set_range != NULL);
    CHECK(get_range != NULL);
    CHECK(get_fps != NULL);
    got = get_range(link, NULL);
    CHECK_NEAR_DBL(got.minimum, 30.0, 1e-6);
    CHECK_NEAR_DBL(got.maximum, 60.0, 1e-6);
    CHECK_NEAR_DBL(got.preferred, 60.0, 1e-6);
    set.minimum = 15.0f;
    set.maximum = 30.0f;
    set.preferred = 30.0f;
    set_range(link, NULL, set);
    got = get_range(link, NULL);
    CHECK_NEAR_DBL(got.minimum, 15.0, 1e-6);
    CHECK_NEAR_DBL(got.maximum, 30.0, 1e-6);
    CHECK_NEAR_DBL(got.preferred, 30.0, 1e-6);
    CHECK_EQ_LL(get_fps(link, NULL), 30);
    add = (add_fn)cadisplay_link_test_imp("addToRunLoop:forMode:", 0);
    add(link, NULL, NULL, NULL);
    for (i = 0; i < 4; i++) {
        tick_once();
        (void)mock_pump_main_queue();
    }
    CHECK_EQ_LL(mock_target_fires, 2);
}

static void test_clock_24mhz(void) {
    add_fn add;
    double_getter_fn ts_get;
    void *link;
    double ts;
    int i;
    test_setup();
    mock_tb_24mhz = 1;
    mock_tb_numer = 1000;
    mock_tb_denom = 24;
    CHECK_EQ_LL(cadisplay_link_install_hooks(), 0);
    link = make_link();
    CHECK(link != NULL);
    add = (add_fn)cadisplay_link_test_imp("addToRunLoop:forMode:", 0);
    add(link, NULL, NULL, NULL);
    for (i = 0; i < 3; i++) {
        tick_once();
        (void)mock_pump_main_queue();
    }
    CHECK_EQ_LL(mock_target_fires, 3);
    ts_get = (double_getter_fn)cadisplay_link_test_imp("timestamp", 0);
    ts = ts_get(link, NULL);
    /* Timestamp tracks the mono clock (seconds) within a
     * microsecond, despite the 24 MHz timebase conversion. */
    CHECK_NEAR_DBL(ts, (double)mock_mono_ns * 1e-9, 1e-6);
}

/* 085 v2: CACurrentMediaTime and _startTimer:'s _lastUpdateTime read the
 * Mach clock. If CLOCK_MONOTONIC stalls or slews after the offset was
 * measured, snapshot ticks must still advance with mach_absolute_time. */
static void test_snapshot_mach_domain(void) {
    const uint64_t pump_ns = 16666667;
    test_setup();
    CHECK_EQ_LL(cadisplay_link_install_hooks(), 0);
    void *link = make_link();
    add_fn add = (add_fn)cadisplay_link_test_imp("addToRunLoop:forMode:", 0);
    double_getter_fn ts = (double_getter_fn)cadisplay_link_test_imp("timestamp", 0);
    add(link, NULL, NULL, NULL);
    mock_mach_ticks = 5000000000ULL;
    lsk_cadisplay_snapshot_pulse(pump_ns);
    CHECK_EQ_LL(mock_pump_main_queue(), 1);
    double first = ts(link, NULL);
    CHECK_NEAR_DBL(first, 5.0, 1e-9);
    /* Monotonic frozen; Mach clock moves 100 ms per pulse. */
    for (int i = 1; i <= 3; i++) {
        mock_mach_ticks += 100000000ULL;
        lsk_cadisplay_snapshot_pulse(pump_ns);
        CHECK_EQ_LL(mock_pump_main_queue(), 1);
        CHECK_NEAR_DBL(ts(link, NULL), first + 0.1 * i, 1e-9);
    }
}

/* The device pump samples at 50 ms. A 30 Hz link can use every sample;
 * a stalled main queue gets one fresh timestamp when it finally drains. */
static void test_snapshot_clock(void) {
    const uint64_t pump_ns = 50000000;
    cadisplay_link_stats_t stats;
    test_setup();
    lsk_cadisplay_snapshot_pulse(pump_ns);
    CHECK_EQ_LL(mock_pending_n, 0);
    CHECK_EQ_LL(cadisplay_link_install_hooks(), 0);
    void *link = make_link();
    lsk_cadisplay_snapshot_pulse(pump_ns);
    CHECK_EQ_LL(mock_pump_main_queue(), 0);
    CHECK_EQ_LL(mock_target_fires, 0);
    CHECK_EQ_LL(cadisplay_link_stats(&stats), 0);
    CHECK_EQ_LL(stats.ticks, 0);

    add_fn add = (add_fn)cadisplay_link_test_imp("addToRunLoop:forMode:", 0);
    set_fps_fn set_fps = (set_fps_fn)cadisplay_link_test_imp("setPreferredFramesPerSecond:", 0);
    double_getter_fn ts = (double_getter_fn)cadisplay_link_test_imp("timestamp", 0);
    double_getter_fn target_ts = (double_getter_fn)cadisplay_link_test_imp("targetTimestamp", 0);
    add(link, NULL, NULL, NULL);
    set_fps(link, NULL, 30);
    for (int i = 0; i < 20; i++) {
        lsk_cadisplay_snapshot_pulse(pump_ns);
        mock_mono_ns += pump_ns;
        mock_mach_ticks += pump_ns;
    }
    CHECK_EQ_LL(mock_target_fires, 0);
    CHECK_EQ_LL(mock_pump_main_queue(), 1);
    CHECK_EQ_LL(mock_target_fires, 1);
    /* Stamped with the newest pump slot (the 20th pulse, at 1.95 s), not
     * with the time main finally drained; the target is the next slot. */
    CHECK_NEAR_DBL(ts(link, NULL), 1.95, 1e-9);
    CHECK_NEAR_DBL(target_ts(link, NULL), 2.0, 1e-9);
    mock_mono_ns += pump_ns;
    mock_mach_ticks += pump_ns;
    lsk_cadisplay_snapshot_pulse(pump_ns);
    CHECK_EQ_LL(mock_pump_main_queue(), 1);
    CHECK_EQ_LL(mock_target_fires, 2);

    /* A 10 ms pump cannot fire a 30 Hz link after only 10 or 30 ms. */
    for (int i = 1; i <= 4; i++) {
        mock_mono_ns += 10000000;
        mock_mach_ticks += 10000000;
        lsk_cadisplay_snapshot_pulse(10000000);
        CHECK_EQ_LL(mock_pump_main_queue(), 1);
        CHECK_EQ_LL(mock_target_fires, i == 4 ? 3 : 2);
    }
    CHECK_NEAR_DBL(target_ts(link, NULL) - ts(link, NULL), 0.04, 1e-9);
    set_paused_fn pause = (set_paused_fn)cadisplay_link_test_imp("setPaused:", 0);
    lsk_cadisplay_snapshot_pulse(pump_ns);
    pause(link, NULL, 1);
    mock_mono_ns += pump_ns;
    mock_mach_ticks += pump_ns;
    CHECK_EQ_LL(mock_pump_main_queue(), 1);
    CHECK_EQ_LL(mock_target_fires, 3);
    pause(link, NULL, 0);
    lsk_cadisplay_snapshot_pulse(pump_ns);
    add_fn remove = (add_fn)cadisplay_link_test_imp("removeFromRunLoop:forMode:", 0);
    remove(link, NULL, NULL, NULL);
    mock_mono_ns += pump_ns;
    mock_mach_ticks += pump_ns;
    CHECK_EQ_LL(mock_pump_main_queue(), 1);
    CHECK_EQ_LL(mock_target_fires, 3);
}

/* A timer turn can already be queued when registration changes. Slots above
 * 31 still fire in registry order, even with holes below and between them. */
static void test_snapshot_sparse_registrations(void) {
    test_setup();
    CHECK_EQ_LL(cadisplay_link_install_hooks(), 0);
    add_fn add = (add_fn)cadisplay_link_test_imp("addToRunLoop:forMode:", 0);
    add_fn remove = (add_fn)cadisplay_link_test_imp("removeFromRunLoop:forMode:", 0);
    void *links[CADISPLAYLINK_MAX_LINKS];
    for (unsigned i = 0; i < CADISPLAYLINK_MAX_LINKS; i++) links[i] = make_link();
    void *highest = links[CADISPLAYLINK_MAX_LINKS - 1];
    void *middle = links[CADISPLAYLINK_MAX_LINKS / 2];
    add(highest, NULL, NULL, NULL);
    add(links[0], NULL, NULL, NULL);
    lsk_cadisplay_snapshot_pulse(16666666);
    remove(links[0], NULL, NULL, NULL);
    add(middle, NULL, NULL, NULL);
    CHECK_EQ_LL(mock_pump_main_queue(), 1);
    CHECK_EQ_LL(mock_target_fires, 2);
    CHECK(mock_msgsend_log[0].arg == middle && mock_msgsend_log[1].arg == highest);

    lsk_cadisplay_snapshot_pulse(16666666);
    remove(middle, NULL, NULL, NULL);
    remove(highest, NULL, NULL, NULL);
    CHECK_EQ_LL(mock_pump_main_queue(), 1);
    CHECK_EQ_LL(mock_target_fires, 2);
    lsk_cadisplay_snapshot_pulse(16666666);
    CHECK_EQ_LL(mock_pump_main_queue(), 0);
    add(highest, NULL, NULL, NULL);
    mock_mono_ns += 16666666;
    lsk_cadisplay_snapshot_pulse(16666666);
    CHECK_EQ_LL(mock_pump_main_queue(), 1);
    CHECK_EQ_LL(mock_target_fires, 3);
    CHECK(mock_target_last_link == highest);
}

static void *second_link;
static void replace_during_fire(void *self) {
    invalidate_fn invalidate = (invalidate_fn)cadisplay_link_test_imp("invalidate", 0);
    add_fn add = (add_fn)cadisplay_link_test_imp("addToRunLoop:forMode:", 0);
    invalidate(second_link, NULL);
    second_link = make_link();
    add(second_link, NULL, NULL, NULL);
    invalidate(self, NULL);
    CHECK_EQ_LL(mock_retains, 2); /* replacement + executing receiver */
    lsk_cadisplay_snapshot_pulse(50000000);
    mock_on_fire = NULL;
}

static void test_snapshot_reentrant_callback(void) {
    cadisplay_link_stats_t stats;
    test_setup();
    CHECK_EQ_LL(cadisplay_link_install_hooks(), 0);
    add_fn add = (add_fn)cadisplay_link_test_imp("addToRunLoop:forMode:", 0);
    void *first = make_link();
    second_link = make_link();
    add(first, NULL, NULL, NULL);
    add(second_link, NULL, NULL, NULL);
    mock_on_fire = replace_during_fire;
    lsk_cadisplay_snapshot_pulse(50000000);
    CHECK_EQ_LL(mock_pump_main_queue(), 1);
    CHECK_EQ_LL(mock_pending_n, 0);
    CHECK_EQ_LL(mock_target_fires, 1);
    CHECK_EQ_LL(mock_retains, 1);
    CHECK_EQ_LL(cadisplay_link_stats(&stats), 0);
    CHECK_EQ_LL(stats.dropped, 1);
    mock_mono_ns += 50000000;
    lsk_cadisplay_snapshot_pulse(50000000);
    CHECK_EQ_LL(mock_pump_main_queue(), 1);
    CHECK_EQ_LL(mock_target_fires, 2);
    CHECK(mock_target_last_link == second_link);
}

static void test_missing_symbol(void) {
    test_setup();
    mock_missing_symbol = "objc_msgSend";
    CHECK_EQ_LL(cadisplay_link_install_hooks(), -1);
    CHECK(cadisplay_link_test_imp("timestamp", 0) == NULL);
    mock_missing_symbol = NULL;
    CHECK_EQ_LL(cadisplay_link_install_hooks(), 0);
}

static double mock_scroll_previous;
static void mock_smooth_scroll(void *link) {
    double_getter_fn ts = (double_getter_fn)cadisplay_link_test_imp("timestamp", 0);
    double_getter_fn target = (double_getter_fn)cadisplay_link_test_imp("targetTimestamp", 0);
    double update = ts(link, NULL);
    CHECK_NEAR_DBL((update - mock_scroll_previous) * 1000.0, 80.0, 1e-6);
    CHECK(target(link, NULL) > update);
    mock_scroll_previous = update;
}

static void test_scroll_link_timestamps(void) {
    test_setup();
    CHECK_EQ_LL(cadisplay_link_install_hooks(), 0);
    /* cfprefsd_test checks the startup input. Here check the actual link
     * accessor used by the false branch at 0x18974e9f8. */
    void *link = make_link();
    add_fn add = (add_fn)cadisplay_link_test_imp("addToRunLoop:forMode:", 0);
    add(link, NULL, NULL, NULL);
    mock_scroll_previous = 1.0;
    mock_on_fire = mock_smooth_scroll;
    for (int i = 0; i < 32; i++) {
        mock_mono_ns += 80000000;
        mock_mach_ticks = (uint64_t)mock_mono_ns;
        lsk_cadisplay_snapshot_pulse(80000000);
        CHECK_EQ_LL(mock_pump_main_queue(), 1);
        CHECK_EQ_LL(mock_target_fires, i + 1);
    }
}

static void test_snapshot_60hz_pacing(void) {
    const uint64_t pump_60 = 1000000000ULL / 60ULL; /* 16666666 ns */
    add_fn add;
    set_fps_fn set_fps;
    double_getter_fn ts, target_ts;
    void *link;

    /* 1. 60 Hz link on 60 Hz monotonic pump with realistic wakeup/dispatch
     * jitter and post-stall catch-up (<16.67 ms): never drop a pump beat. */
    test_setup();
    CHECK_EQ_LL(cadisplay_link_install_hooks(), 0);
    add = (add_fn)cadisplay_link_test_imp("addToRunLoop:forMode:", 0);
    set_fps = (set_fps_fn)cadisplay_link_test_imp("setPreferredFramesPerSecond:", 0);
    ts = (double_getter_fn)cadisplay_link_test_imp("timestamp", 0);
    target_ts = (double_getter_fn)cadisplay_link_test_imp("targetTimestamp", 0);
    link = make_link();
    set_fps(link, NULL, 60);
    add(link, NULL, NULL, NULL);
    {
        const int64_t deltas_ns[] = {
            16666666, 16200000, 17100000, 15800000, 12000000, 16600000, 16700000, 16400000
        };
        double prev = 0.0;
        for (size_t i = 0; i < sizeof(deltas_ns) / sizeof(deltas_ns[0]); i++) {
            mock_mono_ns += deltas_ns[i];
            mock_mach_ticks = (uint64_t)mock_mono_ns;
            lsk_cadisplay_snapshot_pulse(pump_60);
            CHECK_EQ_LL(mock_pump_main_queue(), 1);
            CHECK_EQ_LL(mock_target_fires, (long long)(i + 1));
            double cur = ts(link, NULL);
            CHECK(cur > prev);
            CHECK_NEAR_DBL(target_ts(link, NULL) - cur, (double)pump_60 * 1e-9, 1e-9);
            prev = cur;
        }
    }

    /* 2. 30 Hz link on 60 Hz monotonic pump with +/-1.5 ms jitter: skips odd
     * ticks and fires every even tick instead of dropping to 20 Hz. */
    test_setup();
    CHECK_EQ_LL(cadisplay_link_install_hooks(), 0);
    add = (add_fn)cadisplay_link_test_imp("addToRunLoop:forMode:", 0);
    set_fps = (set_fps_fn)cadisplay_link_test_imp("setPreferredFramesPerSecond:", 0);
    link = make_link();
    set_fps(link, NULL, 30);
    add(link, NULL, NULL, NULL);
    {
        /* Alternating slightly-early/slightly-late 60 Hz ticks. */
        const int64_t deltas_ns[] = {
            16666666, /* tick 0: fire #1 */
            16500000, /* tick 1: skip (~16.5 ms) */
            16100000, /* tick 2: fire #2 (~32.6 ms, within slack) */
            17200000, /* tick 3: skip (~17.2 ms) */
            15500000, /* tick 4: fire #3 (~32.7 ms, within slack) */
            16666666, /* tick 5: skip (~16.7 ms) */
            16666666  /* tick 6: fire #4 (~33.3 ms) */
        };
        const int expected[] = { 1, 1, 2, 2, 3, 3, 4 };
        for (size_t i = 0; i < sizeof(deltas_ns) / sizeof(deltas_ns[0]); i++) {
            mock_mono_ns += deltas_ns[i];
            mock_mach_ticks = (uint64_t)mock_mono_ns;
            lsk_cadisplay_snapshot_pulse(pump_60);
            CHECK_EQ_LL(mock_pump_main_queue(), 1);
            CHECK_EQ_LL(mock_target_fires, expected[i]);
        }
    }
}

static void test_kill_switch(void) {
    test_setup();
    mock_getenv_result = "1";
    CHECK_EQ_LL(cadisplay_link_install_hooks(), -1);
    mock_getenv_result = NULL;
    CHECK_EQ_LL(cadisplay_link_install_hooks(), 0);
    mock_getenv_result = "0";
    cadisplay_link_test_reset();
    CHECK_EQ_LL(cadisplay_link_install_hooks(), 0);
}

typedef void *(*screen_init_fn)(void *, void *, void *, _Bool);
static screen_init_fn installed_screen_init;
static void *(*installed_screen_get)(void *, void *);
static void *screen_init_sel, *screen_get_sel;

static void *screen_get(void *self, void *sel) { (void)self; (void)sel; return NULL; }
static void *screen_init(void *self, void *sel, void *cfg, _Bool force_main) {
    assert(sel == screen_init_sel);
    if ((cfg == &mock_decoded_configs[0] || cfg == &mock_decoded_configs[1]) && force_main) {
        /* UIKit may synchronously request the configuration during init. */
        assert(installed_screen_get(self, screen_get_sel) == cfg);
    }
    return cfg; /* expose exactly what the original initializer received */
}
static void *init_primary_screen(void *self) {
    return installed_screen_init(self, screen_init_sel, NULL, 1);
}
static void test_initial_screen_configuration(void) {
    test_setup();
    mock_screen_test = 1;
    mock_class_add(&mock_screen_class, "initWithDisplayConfiguration:forceMainScreen:", (void *)screen_init, 0);
    mock_class_add(&mock_screen_class, "displayConfiguration", (void *)screen_get, 0);
    CHECK_EQ_LL(cadisplay_link_install_hooks(), 0);
    screen_init_sel = mock_sel_register("initWithDisplayConfiguration:forceMainScreen:");
    screen_get_sel = mock_sel_register("displayConfiguration");
    mock_sel_register("alloc");
    mock_sel_register("initWithXPCDictionary:");
    installed_screen_init = mock_method_getImplementation(mock_class_getInstanceMethod(&mock_screen_class, screen_init_sel));
    installed_screen_get = mock_method_getImplementation(mock_class_getInstanceMethod(&mock_screen_class, screen_get_sel));
    CHECK(installed_screen_init != screen_init);

    char external;
    CHECK(installed_screen_init(&external, screen_init_sel, &external, 0) == &external);
    CHECK(installed_screen_init(&external, screen_init_sel, &external, 1) == &external);
    CHECK(installed_screen_init(&external, screen_init_sel, NULL, 0) == NULL);
    mock_missing_symbol = "xpc_dictionary_create";
    CHECK(init_primary_screen(NULL) == NULL); /* decode failure is not a successful registration */
    mock_missing_symbol = NULL;

    pthread_t thread;
    void *result = NULL;
    CHECK_EQ_LL(pthread_barrier_init(&decode_barrier, NULL, 2), 0);
    CHECK_EQ_LL(pthread_create(&thread, NULL, init_primary_screen, NULL), 0);
    void *primary = init_primary_screen(NULL);
    CHECK_EQ_LL(pthread_join(thread, &result), 0);
    CHECK(primary && result == primary);
    CHECK_EQ_LL(pthread_barrier_destroy(&decode_barrier), 0);
    CHECK(mock_discarded_config && mock_discarded_config != primary);
    mock_screen_test = 0;
}

/* A UIScreen built before the hooks (Spotify: SDK code reads
 * +[UIScreen mainScreen] before the first install) keeps a nil
 * configuration and UIKit's 1.0 scale. The getter answers the primary
 * configuration and schedules one main-queue -_updateDisplayConfiguration:. */
static void *screen_cfg_value;
static void *screen_get_value(void *self, void *sel) { (void)self; (void)sel; return screen_cfg_value; }
static unsigned count_updates(void *screen, void *cfg) {
    unsigned n = 0;
    for (unsigned i = 0; i < screen_update_n; i++)
        if (screen_updates[i] == screen && (!cfg || screen_update_cfgs[i] == cfg))
            n++;
    return n;
}
static void test_early_screen_repaired(void) {
    test_setup();
    mock_screen_test = 1;
    screen_single_decoder = 1;
    screen_update_n = 0;
    mock_decoded_count = 0;
    screen_cfg_value = NULL;
    mock_screen_class.instance_method_n = 0; /* drop IMPs hooked by the previous install */
    mock_class_add(&mock_screen_class, "initWithDisplayConfiguration:forceMainScreen:", (void *)screen_init, 0);
    mock_class_add(&mock_screen_class, "displayConfiguration", (void *)screen_get_value, 0);
    CHECK_EQ_LL(cadisplay_link_install_hooks(), 0);
    void *get_sel = mock_sel_register("displayConfiguration");
    mock_sel_register("alloc");
    mock_sel_register("initWithXPCDictionary:");
    void *(*get)(void *, void *) =
        mock_method_getImplementation(mock_class_getInstanceMethod(&mock_screen_class, get_sel));
    CHECK(get != screen_get_value);

    char early_screen, other_screen;
    void *primary = get(&early_screen, get_sel);
    CHECK(primary != NULL);
    CHECK(get(&early_screen, get_sel) == primary);
    CHECK(get(&other_screen, get_sel) == primary);
    CHECK_EQ_LL(count_updates(&early_screen, NULL), 0); /* never inside the getter */
    CHECK_EQ_LL(mock_pump_main_queue(), 1);              /* scheduled once */
    CHECK_EQ_LL(count_updates(&early_screen, primary), 1);
    CHECK_EQ_LL(count_updates(&other_screen, NULL), 0);
    CHECK(get(&early_screen, get_sel) == primary);
    CHECK_EQ_LL(mock_pump_main_queue(), 0);

    /* A configuration UIKit attached before the main queue ran wins. */
    test_setup();
    mock_screen_test = 1;
    screen_update_n = 0;
    mock_decoded_count = 0;
    screen_cfg_value = NULL;
    mock_screen_class.instance_method_n = 0; /* drop IMPs hooked by the previous install */
    mock_class_add(&mock_screen_class, "initWithDisplayConfiguration:forceMainScreen:", (void *)screen_init, 0);
    mock_class_add(&mock_screen_class, "displayConfiguration", (void *)screen_get_value, 0);
    CHECK_EQ_LL(cadisplay_link_install_hooks(), 0);
    get_sel = mock_sel_register("displayConfiguration");
    mock_sel_register("alloc");
    mock_sel_register("initWithXPCDictionary:");
    get = mock_method_getImplementation(mock_class_getInstanceMethod(&mock_screen_class, get_sel));
    CHECK(get(&early_screen, get_sel) != NULL);
    char attached;
    screen_cfg_value = &attached;
    CHECK(get(&early_screen, get_sel) == &attached);
    CHECK_EQ_LL(mock_pump_main_queue(), 1);
    CHECK_EQ_LL(count_updates(&early_screen, NULL), 0);
    screen_cfg_value = NULL;
    screen_single_decoder = 0;
    mock_screen_test = 0;
}

static void mrc_invalidate_in_fire(void *self) {
    invalidate_fn invalidate = (invalidate_fn)cadisplay_link_test_imp("invalidate", 0);
    int idx = mock_obj_index(self);
    CHECK(idx > 0 && mock_obj_dealloced[idx] == 0);
    invalidate(self, NULL);
    /* Still retained by cdl_fire_async until the callback returns. */
    CHECK(mock_obj_dealloced[idx] == 0 && mock_obj_rc[idx] == 1);
}

/* Reproduces WKDisplayLinkHandler's MRC ownership: an unretained ivar holds
 * the autoreleased link returned by +displayLinkWithTarget:selector:, relying
 * on -addToRunLoop:forMode: to retain it until -invalidate (or removal). */
static void test_runloop_retains_link_mrc(void) {
    cadisplay_link_stats_t st;
    test_setup();
    mock_mrc_test = 1;
    CHECK_EQ_LL(cadisplay_link_install_hooks(), 0);

    factory_fn factory = (factory_fn)cadisplay_link_test_imp("displayLinkWithTarget:selector:", 1);
    add_fn add = (add_fn)cadisplay_link_test_imp("addToRunLoop:forMode:", 0);
    add_fn rem = (add_fn)cadisplay_link_test_imp("removeFromRunLoop:forMode:", 0);
    invalidate_fn inv = (invalidate_fn)cadisplay_link_test_imp("invalidate", 0);
    void *(*disp)(void *, void *) = (void *(*)(void *, void *))cadisplay_link_test_imp("display", 0);
    double_getter_fn max_refresh = (double_getter_fn)cadisplay_link_test_imp("maximumRefreshRate", 0);

    /* 1. WKDisplayLinkHandler pattern: create -> addToRunLoop -> ARP drain -> display + invalidate. */
    void *link = factory(NULL, NULL, mock_target_obj, mock_fire_sel);
    int idx = mock_obj_index(link);
    CHECK(idx > 0 && mock_obj_rc[idx] == 1 && mock_arp_n == 1);
    add(link, NULL, NULL, NULL);
    CHECK_EQ_LL(mock_obj_rc[idx], 2);
    add(link, NULL, NULL, NULL); /* idempotent: must not double-retain */
    CHECK_EQ_LL(mock_obj_rc[idx], 2);
    mock_drain_arp();
    CHECK_EQ_LL(mock_obj_rc[idx], 1);
    CHECK_EQ_LL(mock_obj_dealloced[idx], 0);
    CHECK(disp(link, NULL) == NULL);
    CHECK_NEAR_DBL(max_refresh(link, NULL), 1.0 / 60.0, 1e-9);
    inv(link, NULL);
    CHECK_EQ_LL(mock_obj_rc[idx], 0);
    CHECK_EQ_LL(mock_obj_dealloced[idx], 1);
    CHECK_EQ_LL(mock_retains, 0);
    CHECK_EQ_LL(cadisplay_link_stats(&st), 0);
    CHECK_EQ_LL(st.links_live, 0);

    /* 2. removeFromRunLoop: releases the runloop retain and triggers dealloc when unretained. */
    void *link2 = factory(NULL, NULL, mock_target_obj, mock_fire_sel);
    int idx2 = mock_obj_index(link2);
    add(link2, NULL, NULL, NULL);
    mock_drain_arp();
    CHECK_EQ_LL(mock_obj_rc[idx2], 1);
    CHECK_EQ_LL(mock_obj_dealloced[idx2], 0);
    rem(link2, NULL, NULL, NULL);
    CHECK_EQ_LL(mock_obj_rc[idx2], 0);
    CHECK_EQ_LL(mock_obj_dealloced[idx2], 1);
    CHECK_EQ_LL(mock_retains, 0);
    CHECK_EQ_LL(cadisplay_link_stats(&st), 0);
    CHECK_EQ_LL(st.links_live, 0);

    /* 3. Never added to a run loop: ARP drain frees the link and registry slot. */
    void *link3 = factory(NULL, NULL, mock_target_obj, mock_fire_sel);
    int idx3 = mock_obj_index(link3);
    mock_drain_arp();
    CHECK_EQ_LL(mock_obj_rc[idx3], 0);
    CHECK_EQ_LL(mock_obj_dealloced[idx3], 1);
    CHECK_EQ_LL(mock_retains, 0);

    /* 4. Callback invalidating its own unretained link: kept alive until callback returns. */
    void *link4 = factory(NULL, NULL, mock_target_obj, mock_fire_sel);
    int idx4 = mock_obj_index(link4);
    add(link4, NULL, NULL, NULL);
    mock_drain_arp();
    mock_on_fire = mrc_invalidate_in_fire;
    tick_once();
    CHECK_EQ_LL(mock_pump_main_queue(), 1);
    CHECK_EQ_LL(mock_obj_rc[idx4], 0);
    CHECK_EQ_LL(mock_obj_dealloced[idx4], 1);
    CHECK_EQ_LL(mock_retains, 0);
    CHECK_EQ_LL(mock_orig_dealloc_calls, 4);
    mock_link_retains = 0; /* tracked via per-object rc in MRC mode */
    mock_mrc_test = 0;
}

/* 090: the update-cycle clock advances on every pump turn and input
 * delivery even with no link registered (tap-started transitions). */
extern uint64_t g_cdl_test_model_publishes;
void lsk_cadisplay_publish_model_time_now(void);
static void test_model_time_without_links(void) {
    uint64_t before = g_cdl_test_model_publishes;
    for (int i = 0; i < 60; i++) lsk_cadisplay_publish_model_time_now();
    CHECK_EQ_LL((long long)(g_cdl_test_model_publishes - before), 60);
}

/* ------------------------------------------------------------------ */
/* w22: FBSDisplayMonitor fallback (Aidoku share sheet SIGTRAP)          */
/* ------------------------------------------------------------------ */

typedef void *(*fbs_init_fn)(void *, void *, void *, void *);
typedef void *(*id_getter_fn)(void *, void *);
typedef void *(*id_arg_fn)(void *, void *, void *);

static void *fbs_imp(const char *name) {
    mock_method_t *m = (mock_method_t *)mock_class_getInstanceMethod(&mock_monitor_class, mock_sel_register(name));
    return m ? m->imp : NULL;
}

static void fbs_setup(unsigned long displays) {
    test_setup();
    mock_fbs_test = 1;
    mock_display_count = displays;
    mock_fbs_orig_init_calls = 0;
    mock_nsobject_init_calls = 0;
    mock_fbs_orig_cfg_ret = mock_fbs_orig_ident_ret = mock_fbs_orig_conn_ret = mock_fbs_orig_for_ret = NULL;
    mock_set_arg = NULL;
    memset(&mock_monitor_class, 0, sizeof(mock_monitor_class));
    mock_monitor_class.name = "FBSDisplayMonitor";
    mock_class_add(&mock_monitor_class, "_initWithBookendObserver:transformer:", (void *)mock_fbs_real_init, 0);
    mock_class_add(&mock_monitor_class, "mainConfiguration", (void *)mock_fbs_real_cfg, 0);
    mock_class_add(&mock_monitor_class, "mainIdentity", (void *)mock_fbs_real_ident, 0);
    mock_class_add(&mock_monitor_class, "connectedIdentities", (void *)mock_fbs_real_conn, 0);
    mock_class_add(&mock_monitor_class, "configurationForIdentity:", (void *)mock_fbs_real_for, 0);
    mock_class_add(&mock_nsobject_class, "init", (void *)mock_nsobject_init, 0);
    CHECK_EQ_LL(cadisplay_link_install_hooks(), 0);
    CHECK(strstr(mock_log_buf, "FBSDisplayMonitor hooks installed") != NULL);
}

static void test_fbs_monitor_fallback(void) {
    void *mon = mock_alloc_object();
    fbs_setup(0);
    fbs_init_fn init = (fbs_init_fn)fbs_imp("_initWithBookendObserver:transformer:");
    CHECK(init != (fbs_init_fn)mock_fbs_real_init);
    CHECK(init(mon, NULL, NULL, NULL) == mon);
    CHECK(init(mon, NULL, NULL, NULL) == mon);
    CHECK_EQ_LL(mock_fbs_orig_init_calls, 0);
    CHECK_EQ_LL(mock_nsobject_init_calls, 2);
    const char *msg = "FBSDisplayMonitor fallback init (no CADisplay)";
    const char *first = strstr(mock_log_buf, msg);
    CHECK(first != NULL && strstr(first + 1, msg) == NULL); /* logged once */

    CHECK(((id_getter_fn)fbs_imp("mainConfiguration"))(mon, NULL) == &mock_cfg_obj);
    CHECK(((id_getter_fn)fbs_imp("mainIdentity"))(mon, NULL) == &mock_ident_obj);
    CHECK(((id_getter_fn)fbs_imp("connectedIdentities"))(mon, NULL) == &mock_set_obj);
    CHECK(mock_set_arg == &mock_ident_obj);
    id_arg_fn for_ident = (id_arg_fn)fbs_imp("configurationForIdentity:");
    CHECK(for_ident(mon, NULL, &mock_ident_obj) == &mock_cfg_obj);
    CHECK(for_ident(mon, NULL, &mock_other_ident) == NULL);
    CHECK(for_ident(mon, NULL, NULL) == NULL);

    /* Originals win whenever they answer. */
    static char real_cfg, real_ident;
    mock_fbs_orig_cfg_ret = &real_cfg;
    mock_fbs_orig_ident_ret = &real_ident;
    mock_fbs_orig_conn_ret = &mock_orig_set_obj;
    mock_fbs_orig_for_ret = &real_cfg;
    CHECK(((id_getter_fn)fbs_imp("mainConfiguration"))(mon, NULL) == &real_cfg);
    CHECK(((id_getter_fn)fbs_imp("mainIdentity"))(mon, NULL) == &real_ident);
    CHECK(((id_getter_fn)fbs_imp("connectedIdentities"))(mon, NULL) == &mock_orig_set_obj);
    CHECK(for_ident(mon, NULL, &mock_other_ident) == &real_cfg);

    /* Idempotent: a second install attempt does not wrap the hooks again. */
    CHECK_EQ_LL(cadisplay_link_install_hooks(), 0);
    CHECK((fbs_init_fn)fbs_imp("_initWithBookendObserver:transformer:") == init);
    mock_fbs_test = 0;
}

static void test_fbs_monitor_with_display(void) {
    void *mon = mock_alloc_object();
    fbs_setup(1);
    fbs_init_fn init = (fbs_init_fn)fbs_imp("_initWithBookendObserver:transformer:");
    CHECK(init(mon, NULL, NULL, NULL) == mon);
    CHECK_EQ_LL(mock_fbs_orig_init_calls, 1);
    CHECK_EQ_LL(mock_nsobject_init_calls, 0);
    CHECK(strstr(mock_log_buf, "fallback init") == NULL);
    mock_fbs_test = 0;
}

static void test_fbs_monitor_absent(void) {
    test_setup();
    /* No FBSDisplayMonitor / CADisplay classes: install still succeeds. */
    CHECK_EQ_LL(cadisplay_link_install_hooks(), 0);
    CHECK(strstr(mock_log_buf, "FBSDisplayMonitor hooks installed") == NULL);
}

/* ------------------------------------------------------------------ */
/* w22: links on a non-main NSRunLoop (React Native JS thread)          */
/* ------------------------------------------------------------------ */

static void test_nonmain_runloop_link(void) {
    test_setup();
    mock_cf_enabled = 1;
    mock_cf_src_n = 0;
    mock_cf_rl_rc = mock_cf_wakeups = mock_cf_removes = 0;
    mock_cf_wake_rl = mock_cf_add_mode = NULL;
    CHECK_EQ_LL(cadisplay_link_install_hooks(), 0);
    add_fn add = (add_fn)cadisplay_link_test_imp("addToRunLoop:forMode:", 0);
    add_fn rem = (add_fn)cadisplay_link_test_imp("removeFromRunLoop:forMode:", 0);
    invalidate_fn inv = (invalidate_fn)cadisplay_link_test_imp("invalidate", 0);

    void *js = make_link();
    void *ui = make_link();
    add(js, NULL, &mock_js_rl_obj, NULL);
    add(js, NULL, &mock_js_rl_obj, NULL); /* second add keeps the one source */
    add(ui, NULL, &mock_main_rl_obj, NULL);
    CHECK_EQ_LL(mock_cf_src_n, 1);
    CHECK(mock_cf_srcs[0].rl == &mock_js_cfrl);
    CHECK(mock_cf_add_mode == mock_common_modes);
    CHECK_EQ_LL(mock_cf_rl_rc, 1);

    /* vsync tick: main link goes to the main queue, JS link to its run loop. */
    tick_once();
    CHECK_EQ_LL(mock_cf_wakeups, 1);
    CHECK(mock_cf_wake_rl == &mock_js_cfrl);
    CHECK_EQ_LL(mock_cf_srcs[0].signalled, 1);
    CHECK_EQ_LL(mock_pending_n, 1);
    CHECK_EQ_LL(mock_pump_main_queue(), 1);
    CHECK_EQ_LL(mock_target_fires, 1);
    CHECK(mock_target_last_link == ui);
    CHECK_EQ_LL(mock_run_js_loop(), 1);
    CHECK_EQ_LL(mock_target_fires, 2);
    CHECK(mock_target_last_link == js);

    /* Snapshot pump: same split. */
    lsk_cadisplay_snapshot_pulse(16666667);
    mock_mono_ns += 16666667;
    mock_mach_ticks += 16666667;
    CHECK_EQ_LL(mock_pump_main_queue(), 1);
    CHECK_EQ_LL(mock_target_fires, 3);
    CHECK(mock_target_last_link == ui);
    CHECK_EQ_LL(mock_cf_wakeups, 2);
    CHECK_EQ_LL(mock_run_js_loop(), 1);
    CHECK(mock_target_last_link == js);

    /* removeFromRunLoop detaches; re-add creates a fresh source. */
    rem(js, NULL, &mock_js_rl_obj, NULL);
    CHECK_EQ_LL(mock_cf_removes, 1);
    CHECK_EQ_LL(mock_cf_srcs[0].invalidated, 1);
    CHECK_EQ_LL(mock_cf_srcs[0].rc, 0);
    CHECK_EQ_LL(mock_cf_rl_rc, 0);
    add(js, NULL, &mock_js_rl_obj, NULL);
    CHECK_EQ_LL(mock_cf_src_n, 2);

    /* A signal pending at invalidate never fires the target. */
    tick_once();
    CHECK_EQ_LL(mock_pump_main_queue(), 1);
    unsigned before = mock_target_fires;
    inv(js, NULL);
    CHECK_EQ_LL(mock_cf_srcs[1].invalidated, 1);
    CHECK_EQ_LL(mock_cf_srcs[1].rc, 0);
    CHECK_EQ_LL(mock_cf_rl_rc, 0);
    CHECK_EQ_LL(mock_run_js_loop(), 0);
    CHECK_EQ_LL(mock_target_fires, before);
    inv(ui, NULL);
    mock_cf_enabled = 0;
}

/* Missing CF symbols: non-main links still fire, on the main queue. */
static void test_nonmain_runloop_without_cf(void) {
    test_setup();
    CHECK_EQ_LL(cadisplay_link_install_hooks(), 0);
    add_fn add = (add_fn)cadisplay_link_test_imp("addToRunLoop:forMode:", 0);
    invalidate_fn inv = (invalidate_fn)cadisplay_link_test_imp("invalidate", 0);
    void *js = make_link();
    add(js, NULL, &mock_js_rl_obj, NULL);
    tick_once();
    CHECK_EQ_LL(mock_pump_main_queue(), 1);
    CHECK_EQ_LL(mock_target_fires, 1);
    inv(js, NULL);
}

/* ------------------------------------------------------------------ */
/* Astra #5: CAFrameRateRangeDefault {0,0,0}, {30,60,0}, {120,120,120} */
/* ------------------------------------------------------------------ */

static void test_frame_rate_range_edge_cases(void) {
    const uint64_t pump_60 = 1000000000ULL / 60ULL;
    add_fn add;
    set_range_fn set_range;
    range_getter_fn get_range;
    long_getter_fn get_fps;
    invalidate_fn inv;
    ca_frame_rate_range_t req, got;
    void *link;

    test_setup();
    CHECK_EQ_LL(cadisplay_link_install_hooks(), 0);
    add = (add_fn)cadisplay_link_test_imp("addToRunLoop:forMode:", 0);
    set_range = (set_range_fn)cadisplay_link_test_imp("setPreferredFrameRateRange:", 0);
    get_range = (range_getter_fn)cadisplay_link_test_imp("preferredFrameRateRange", 0);
    get_fps = (long_getter_fn)cadisplay_link_test_imp("preferredFramesPerSecond", 0);
    inv = (invalidate_fn)cadisplay_link_test_imp("invalidate", 0);
    link = make_link();
    add(link, NULL, NULL, NULL);

    /* 1. CAFrameRateRangeDefault {0,0,0}: preserve {0,0,0} and run at 60 Hz
     * (divisor 1), NEVER 1 Hz (divisor 60). Verify both vsync and snapshot. */
    req.minimum = 0.0f; req.maximum = 0.0f; req.preferred = 0.0f;
    set_range(link, NULL, req);
    got = get_range(link, NULL);
    CHECK_NEAR_DBL(got.minimum, 0.0, 1e-6);
    CHECK_NEAR_DBL(got.maximum, 0.0, 1e-6);
    CHECK_NEAR_DBL(got.preferred, 0.0, 1e-6);
    CHECK_EQ_LL(get_fps(link, NULL), 0);
    for (int i = 0; i < 4; i++) {
        tick_once();
        CHECK_EQ_LL(mock_pump_main_queue(), 1);
    }
    CHECK_EQ_LL(mock_target_fires, 4);
    for (int i = 0; i < 4; i++) {
        mock_mono_ns += (int64_t)pump_60;
        mock_mach_ticks = (uint64_t)mock_mono_ns;
        lsk_cadisplay_snapshot_pulse(pump_60);
        CHECK_EQ_LL(mock_pump_main_queue(), 1);
    }
    CHECK_EQ_LL(mock_target_fires, 8);

    /* 2. {30, 60, 0}: preferred == 0 means no preference, pick max (60 Hz),
     * NOT minimum (30 Hz). */
    mock_target_fires = 0;
    req.minimum = 30.0f; req.maximum = 60.0f; req.preferred = 0.0f;
    set_range(link, NULL, req);
    got = get_range(link, NULL);
    CHECK_NEAR_DBL(got.minimum, 30.0, 1e-6);
    CHECK_NEAR_DBL(got.maximum, 60.0, 1e-6);
    CHECK_NEAR_DBL(got.preferred, 0.0, 1e-6);
    CHECK_EQ_LL(get_fps(link, NULL), 60);
    for (int i = 0; i < 4; i++) {
        tick_once();
        CHECK_EQ_LL(mock_pump_main_queue(), 1);
    }
    CHECK_EQ_LL(mock_target_fires, 4);

    /* 3. {15, 30, 0}: no preference, pick 30 Hz (divisor 2), NOT 15 Hz. */
    mock_target_fires = 0;
    req.minimum = 15.0f; req.maximum = 30.0f; req.preferred = 0.0f;
    set_range(link, NULL, req);
    got = get_range(link, NULL);
    CHECK_NEAR_DBL(got.minimum, 15.0, 1e-6);
    CHECK_NEAR_DBL(got.maximum, 30.0, 1e-6);
    CHECK_NEAR_DBL(got.preferred, 0.0, 1e-6);
    CHECK_EQ_LL(get_fps(link, NULL), 30);
    for (int i = 0; i < 4; i++) {
        tick_once();
        (void)mock_pump_main_queue();
    }
    CHECK_EQ_LL(mock_target_fires, 2);

    /* 4. {20, 45, 0}: no preference, highest supported rate in [20, 45] is 30 Hz. */
    mock_target_fires = 0;
    req.minimum = 20.0f; req.maximum = 45.0f; req.preferred = 0.0f;
    set_range(link, NULL, req);
    CHECK_EQ_LL(get_fps(link, NULL), 30);
    for (int i = 0; i < 4; i++) {
        tick_once();
        (void)mock_pump_main_queue();
    }
    CHECK_EQ_LL(mock_target_fires, 2);

    /* 5. {120, 120, 120}: clamp BOTH minimum and maximum to 60 Hz so maximum
     * never re-expands to 120 after clamping. */
    mock_target_fires = 0;
    req.minimum = 120.0f; req.maximum = 120.0f; req.preferred = 120.0f;
    set_range(link, NULL, req);
    got = get_range(link, NULL);
    CHECK_NEAR_DBL(got.minimum, 60.0, 1e-6);
    CHECK_NEAR_DBL(got.maximum, 60.0, 1e-6);
    CHECK_NEAR_DBL(got.preferred, 60.0, 1e-6);
    CHECK_EQ_LL(get_fps(link, NULL), 60);
    for (int i = 0; i < 4; i++) {
        tick_once();
        CHECK_EQ_LL(mock_pump_main_queue(), 1);
    }
    CHECK_EQ_LL(mock_target_fires, 4);

    /* 6. Restoring {0, 0, 0} after a throttled range (15 Hz) immediately
     * restores 60 Hz pacing. */
    req.minimum = 15.0f; req.maximum = 15.0f; req.preferred = 15.0f;
    set_range(link, NULL, req);
    CHECK_EQ_LL(get_fps(link, NULL), 15);
    req.minimum = 0.0f; req.maximum = 0.0f; req.preferred = 0.0f;
    set_range(link, NULL, req);
    mock_target_fires = 0;
    for (int i = 0; i < 4; i++) {
        tick_once();
        CHECK_EQ_LL(mock_pump_main_queue(), 1);
    }
    CHECK_EQ_LL(mock_target_fires, 4);

    /* A 60 Hz display has one usable rate in [40,60]. The 45 Hz
     * preference must not select 30 while the queue is keeping up. */
    set_range(link, NULL, (ca_frame_rate_range_t){40, 60, 45});
    mock_target_fires = 0;
    for (int i = 0; i < 6; i++) {
        tick_once();
        mock_pump_main_queue();
    }
    CHECK_EQ_LL(mock_target_fires, 6);

    /* Rounding the fractional preference up to 30 would exceed the
     * allowed maximum, even though 20 Hz is inside the range. */
    set_range(link, NULL, (ca_frame_rate_range_t){20, 29.8f, 29.7f});
    mock_target_fires = 0;
    for (int i = 0; i < 6; i++) {
        tick_once();
        mock_pump_main_queue();
    }
    CHECK_EQ_LL(mock_target_fires, 2);

    inv(link, NULL);
}

/* ------------------------------------------------------------------ */
/* Astra #24: multi-mode runloop registration + non-main mode fidelity */
/* ------------------------------------------------------------------ */

static void test_multimode_runloop_registration(void) {
    static char mode_default[] = "NSDefaultRunLoopMode";
    static char mode_tracking[] = "UITrackingRunLoopMode";
    static char mode_private[] = "com.app.PrivateJSMode";
    static char mode_private_copy[] = "com.app.PrivateJSMode";
    static char mode_other[] = "NSOtherUnusedMode";

    test_setup();
    mock_cf_enabled = 1;
    mock_cf_equal_enabled = 1;
    mock_mrc_test = 1;
    mock_cf_src_n = 0;
    mock_cf_rl_rc = mock_cf_wakeups = mock_cf_removes = 0;
    mock_cf_wake_rl = mock_cf_add_mode = mock_cf_last_remove_mode = NULL;
    CHECK_EQ_LL(cadisplay_link_install_hooks(), 0);

    factory_fn factory = (factory_fn)cadisplay_link_test_imp("displayLinkWithTarget:selector:", 1);
    add_fn add = (add_fn)cadisplay_link_test_imp("addToRunLoop:forMode:", 0);
    add_fn rem = (add_fn)cadisplay_link_test_imp("removeFromRunLoop:forMode:", 0);

    /* 1. Main run loop registered in two modes: removing an unadded mode is a
     * no-op; removing one mode keeps the other active and keeps the link
     * retained; removing the last mode stops firing and releases the link. */
    void *ui = factory(NULL, NULL, mock_target_obj, mock_fire_sel);
    int ui_idx = mock_obj_index(ui);
    add(ui, NULL, &mock_main_rl_obj, mode_default);
    add(ui, NULL, &mock_main_rl_obj, mode_tracking);
    mock_drain_arp();
    CHECK_EQ_LL(mock_obj_rc[ui_idx], 1);
    CHECK_EQ_LL(mock_obj_dealloced[ui_idx], 0);

    rem(ui, NULL, &mock_main_rl_obj, mode_other); /* never added: no-op */
    CHECK_EQ_LL(mock_obj_rc[ui_idx], 1);
    tick_once();
    CHECK_EQ_LL(mock_pump_main_queue(), 1);
    CHECK_EQ_LL(mock_target_fires, 1);

    rem(ui, NULL, &mock_main_rl_obj, mode_default); /* tracking still active! */
    CHECK_EQ_LL(mock_obj_rc[ui_idx], 1);
    CHECK_EQ_LL(mock_obj_dealloced[ui_idx], 0);
    tick_once();
    CHECK_EQ_LL(mock_pump_main_queue(), 1);
    CHECK_EQ_LL(mock_target_fires, 2);

    rem(ui, NULL, &mock_main_rl_obj, mode_tracking); /* last mode removed */
    CHECK_EQ_LL(mock_obj_rc[ui_idx], 0);
    CHECK_EQ_LL(mock_obj_dealloced[ui_idx], 1);
    tick_once();
    CHECK_EQ_LL(mock_pump_main_queue(), 0);
    CHECK_EQ_LL(mock_target_fires, 2);

    /* 2. Non-main CFRunLoop registered in a private mode and tracking mode:
     * CFRunLoopAddSource receives the requested private mode (NOT common modes),
     * removing one mode detaches only that mode, and value-equal mode strings
     * (via CFEqual) deduplicate and match on removal. */
    void *js = factory(NULL, NULL, mock_target_obj, mock_fire_sel);
    int js_idx = mock_obj_index(js);
    add(js, NULL, &mock_js_rl_obj, mode_private);
    CHECK_EQ_LL(mock_cf_src_n, 1);
    CHECK(mock_cf_add_mode == mode_private);
    CHECK(mock_cf_add_mode != mock_common_modes);
    CHECK_EQ_LL(mock_cf_srcs[0].mode_n, 1);

    /* Duplicate add with value-equal copy must be a no-op. */
    add(js, NULL, &mock_js_rl_obj, mode_private_copy);
    CHECK_EQ_LL(mock_cf_src_n, 1);
    CHECK_EQ_LL(mock_cf_srcs[0].mode_n, 1);

    /* Second mode on same JS run loop reuses the single CFRunLoopSource. */
    add(js, NULL, &mock_js_rl_obj, mode_tracking);
    CHECK_EQ_LL(mock_cf_src_n, 1);
    CHECK(mock_cf_add_mode == mode_tracking);
    CHECK_EQ_LL(mock_cf_srcs[0].mode_n, 2);
    CHECK_EQ_LL(mock_cf_rl_rc, 1);
    mock_drain_arp();
    CHECK_EQ_LL(mock_obj_rc[js_idx], 1);

    /* Running the JS loop in mode_private fires the link. */
    tick_once();
    CHECK_EQ_LL(mock_pump_main_queue(), 0);
    CHECK_EQ_LL(mock_run_js_loop_mode(mode_private), 1);
    CHECK_EQ_LL(mock_target_fires, 3);

    /* Removing never-added mode or wrong loop is a no-op. */
    rem(js, NULL, &mock_js_rl_obj, mode_other);
    rem(js, NULL, &mock_main_rl_obj, mode_private);
    CHECK_EQ_LL(mock_cf_removes, 0);
    CHECK_EQ_LL(mock_cf_srcs[0].invalidated, 0);
    CHECK_EQ_LL(mock_cf_srcs[0].mode_n, 2);

    /* Remove private mode via its value-equal copy: only mode_private is
     * removed, source stays alive for mode_tracking! */
    rem(js, NULL, &mock_js_rl_obj, mode_private_copy);
    CHECK_EQ_LL(mock_cf_removes, 1);
    CHECK(mock_cf_last_remove_mode == mode_private);
    CHECK_EQ_LL(mock_cf_srcs[0].invalidated, 0);
    CHECK_EQ_LL(mock_cf_srcs[0].mode_n, 1);
    CHECK_EQ_LL(mock_cf_rl_rc, 1);
    CHECK_EQ_LL(mock_obj_rc[js_idx], 1);

    /* Private mode no longer fires, but tracking mode still fires! */
    tick_once();
    CHECK_EQ_LL(mock_run_js_loop_mode(mode_private), 0);
    CHECK_EQ_LL(mock_run_js_loop_mode(mode_tracking), 1);
    CHECK_EQ_LL(mock_target_fires, 4);

    /* Remove final mode_tracking: source is removed, invalidated and released,
     * CFRunLoop refcount drops to 0, link deallocates, and retained modes drop to 0. */
    rem(js, NULL, &mock_js_rl_obj, mode_tracking);
    CHECK_EQ_LL(mock_cf_removes, 2);
    CHECK(mock_cf_last_remove_mode == mode_tracking);
    CHECK_EQ_LL(mock_cf_srcs[0].invalidated, 1);
    CHECK_EQ_LL(mock_cf_srcs[0].rc, 0);
    CHECK_EQ_LL(mock_cf_rl_rc, 0);
    CHECK_EQ_LL(mock_obj_rc[js_idx], 0);
    CHECK_EQ_LL(mock_obj_dealloced[js_idx], 1);
    CHECK_EQ_LL(mock_retains, 0);

    mock_link_retains = 0;
    mock_mrc_test = 0;
    mock_cf_equal_enabled = 0;
    mock_cf_enabled = 0;
}

/* ------------------------------------------------------------------ */
/* Astra #25: concurrent create / add / fire / remove / invalidate     */
/* ------------------------------------------------------------------ */

static int stress_stop;
static factory_fn stress_factory_imp;
static add_fn stress_add_imp;
static add_fn stress_rem_imp;
static invalidate_fn stress_inv_imp;
static set_paused_fn stress_pause_imp;
static set_range_fn stress_range_imp;

static void *stress_worker_lifecycle(void *arg) {
    unsigned id = (unsigned)(uintptr_t)arg;
    for (int iter = 0; iter < 400; iter++) {
        void *target = stress_alloc_obj(1);
        void *link = stress_factory_imp(NULL, NULL, target, mock_fire_sel);
        if (link) {
            int use_js = ((iter + (int)id) & 1) != 0;
            void *rl = use_js ? (void *)&mock_js_rl_obj : (void *)&mock_main_rl_obj;
            stress_add_imp(link, NULL, rl, &stress_mode_a);
            if ((iter & 3) == 0) {
                stress_add_imp(link, NULL, rl, &stress_mode_b);
            }
            if ((iter & 7) == 0) {
                ca_frame_rate_range_t r = { 0.0f, 0.0f, 0.0f };
                stress_range_imp(link, NULL, r);
            }
            if ((iter & 5) == 0) {
                stress_pause_imp(link, NULL, 1);
                stress_pause_imp(link, NULL, 0);
            }
            if ((iter & 3) == 0) {
                stress_rem_imp(link, NULL, rl, &stress_mode_a);
            }
            /* Release caller's target reference BEFORE invalidating so that
             * only the registry holds target; any race between cdl_fire_async's
             * generation check and retain would UAF target under ASan! */
            mock_release(target);
            target = NULL;
            stress_inv_imp(link, NULL);
            /* Drop factory's +1 reference (no autorelease pool in stress mode). */
            mock_release(link);
        }
        if (target) mock_release(target);
    }
    return NULL;
}

static void *stress_worker_tick_and_js(void *arg) {
    (void)arg;
    uint64_t now = 2000000000ULL;
    while (!__atomic_load_n(&stress_stop, __ATOMIC_ACQUIRE)) {
        now += 16666667ULL;
        lsk_cadisplay_vsync_tick(now);
        /* Perform any signalled JS CFRunLoop sources concurrently. */
        for (;;) {
            stress_cf_src_t *src = NULL;
            void (*perf)(void *) = NULL;
            void *info = NULL;
            pthread_mutex_lock(&mock_stress_mu);
            for (unsigned i = 0; i < stress_cf_list_n; i++) {
                stress_cf_src_t *c = stress_cf_list[i];
                if (c->signalled && !c->invalidated) {
                    c->signalled = 0;
                    c->rc++;
                    src = c;
                    perf = c->perform;
                    info = c->info;
                    break;
                }
            }
            pthread_mutex_unlock(&mock_stress_mu);
            if (!src) break;
            if (perf) perf(info);
            mock_cf_release(src);
        }
    }
    return NULL;
}

static void *stress_worker_main_drain(void *arg) {
    (void)arg;
    while (!__atomic_load_n(&stress_stop, __ATOMIC_ACQUIRE)) {
        mock_pending_t item;
        int got = 0;
        pthread_mutex_lock(&mock_stress_mu);
        if (stress_pending_count > 0) {
            item = stress_pending[stress_pending_head];
            stress_pending_head = (stress_pending_head + 1) % STRESS_MAX_PENDING;
            stress_pending_count--;
            got = 1;
        }
        pthread_mutex_unlock(&mock_stress_mu);
        if (got && item.fn) item.fn(item.ctx);
    }
    return NULL;
}

static pthread_barrier_t stress_race_barrier;
static void *stress_race_link;

static void *stress_race_adder(void *arg) {
    (void)arg;
    for (int i = 0; i < 200; i++) {
        pthread_barrier_wait(&stress_race_barrier);
        void *link = stress_race_link;
        stress_add_imp(link, NULL, &mock_js_rl_obj, &stress_mode_a);
        if ((i & 1) == 0) stress_add_imp(link, NULL, &mock_js_rl_obj, &stress_mode_b);
        mock_release(link);
        pthread_barrier_wait(&stress_race_barrier);
    }
    return NULL;
}

static void *stress_race_invalidator(void *arg) {
    (void)arg;
    for (int i = 0; i < 200; i++) {
        pthread_barrier_wait(&stress_race_barrier);
        void *link = stress_race_link;
        stress_inv_imp(link, NULL);
        mock_release(link);
        pthread_barrier_wait(&stress_race_barrier);
    }
    return NULL;
}

static void test_concurrent_create_fire_invalidate_stress(void) {
    test_setup();
    mock_cf_enabled = 1;
    CHECK_EQ_LL(cadisplay_link_install_hooks(), 0);

    stress_factory_imp = (factory_fn)cadisplay_link_test_imp("displayLinkWithTarget:selector:", 1);
    stress_add_imp = (add_fn)cadisplay_link_test_imp("addToRunLoop:forMode:", 0);
    stress_rem_imp = (add_fn)cadisplay_link_test_imp("removeFromRunLoop:forMode:", 0);
    stress_inv_imp = (invalidate_fn)cadisplay_link_test_imp("invalidate", 0);
    stress_pause_imp = (set_paused_fn)cadisplay_link_test_imp("setPaused:", 0);
    stress_range_imp = (set_range_fn)cadisplay_link_test_imp("setPreferredFrameRateRange:", 0);
    (void)mock_sel_register("mainRunLoop");
    (void)mock_sel_register("getCFRunLoop");
    (void)mock_sel_register("dealloc");

    stress_live_targets = 0;
    stress_live_links = 0;
    stress_fires = 0;
    stress_bad_magic = 0;
    stress_cf_live_srcs = 0;
    stress_cf_rl_rc = 0;
    stress_cf_list_n = 0;
    stress_pending_head = stress_pending_tail = stress_pending_count = 0;
    __atomic_store_n(&stress_stop, 0, __ATOMIC_RELEASE);
    mock_stress_mode = 1;

    pthread_t t_life1, t_life2, t_tick, t_main;
    CHECK_EQ_LL(pthread_create(&t_tick, NULL, stress_worker_tick_and_js, NULL), 0);
    CHECK_EQ_LL(pthread_create(&t_main, NULL, stress_worker_main_drain, NULL), 0);
    CHECK_EQ_LL(pthread_create(&t_life1, NULL, stress_worker_lifecycle, (void *)1), 0);
    CHECK_EQ_LL(pthread_create(&t_life2, NULL, stress_worker_lifecycle, (void *)2), 0);

    CHECK_EQ_LL(pthread_join(t_life1, NULL), 0);
    CHECK_EQ_LL(pthread_join(t_life2, NULL), 0);

    /* Direct barrier-synchronized race: addToRunLoop(js_rl) vs invalidate on
     * the exact same link while vsync ticks and JS perform run concurrently. */
    pthread_t t_add, t_inv;
    CHECK_EQ_LL(pthread_barrier_init(&stress_race_barrier, NULL, 3), 0);
    CHECK_EQ_LL(pthread_create(&t_add, NULL, stress_race_adder, NULL), 0);
    CHECK_EQ_LL(pthread_create(&t_inv, NULL, stress_race_invalidator, NULL), 0);
    for (int i = 0; i < 200; i++) {
        void *target = stress_alloc_obj(1);
        void *link = stress_factory_imp(NULL, NULL, target, mock_fire_sel);
        CHECK(link != NULL);
        mock_release(target); /* only registry holds target */
        mock_retain(link);    /* second caller ref for adder + invalidator */
        stress_race_link = link;
        pthread_barrier_wait(&stress_race_barrier);
        pthread_barrier_wait(&stress_race_barrier);
    }
    CHECK_EQ_LL(pthread_join(t_add, NULL), 0);
    CHECK_EQ_LL(pthread_join(t_inv, NULL), 0);
    CHECK_EQ_LL(pthread_barrier_destroy(&stress_race_barrier), 0);

    __atomic_store_n(&stress_stop, 1, __ATOMIC_RELEASE);
    CHECK_EQ_LL(pthread_join(t_tick, NULL), 0);
    CHECK_EQ_LL(pthread_join(t_main, NULL), 0);

    /* Drain any residual pending main-queue callbacks after writers joined. */
    while (stress_pending_count > 0) {
        mock_pending_t item = stress_pending[stress_pending_head];
        stress_pending_head = (stress_pending_head + 1) % STRESS_MAX_PENDING;
        stress_pending_count--;
        if (item.fn) item.fn(item.ctx);
    }

    cadisplay_link_stats_t st;
    CHECK_EQ_LL(cadisplay_link_stats(&st), 0);
    CHECK_EQ_LL(stress_bad_magic, 0);
    CHECK_EQ_LL(stress_live_targets, 0);
    CHECK_EQ_LL(stress_live_links, 0);
    CHECK_EQ_LL(stress_cf_live_srcs, 0);
    CHECK_EQ_LL(stress_cf_rl_rc, 0);
    CHECK_EQ_LL(st.links_live, 0);
    CHECK(st.links_created >= 1000);
    CHECK(stress_fires > 0);

    mock_stress_mode = 0;
    mock_cf_enabled = 0;
}

/* A link added to the main run loop for specific modes fires only while the
 * main run loop runs in one of them; common modes (or nil) fire in any mode
 * that services the main queue. A skipped turn is not replayed later. */
static void test_main_runloop_mode_gate(void) {
    static char mode_default[] = "kCFRunLoopDefaultMode";
    static char mode_tracking[] = "UITrackingRunLoopMode";
    static char mode_tracking_copy[] = "UITrackingRunLoopMode";
    static char mode_common[] = "kCFRunLoopCommonModes";
    for (int any_mode = 0; any_mode < 2; any_mode++) {
        test_setup();
        mock_cf_enabled = 1;
        mock_cf_equal_enabled = 1;
        mock_mode_gate = 1;
        mock_any_mode_env = any_mode;
        mock_common_modes = mode_common;
        CHECK_EQ_LL(cadisplay_link_install_hooks(), 0);
        mock_any_mode_env = 0;
        add_fn add = (add_fn)cadisplay_link_test_imp("addToRunLoop:forMode:", 0);
        invalidate_fn inv = (invalidate_fn)cadisplay_link_test_imp("invalidate", 0);
        void *def = make_link(), *common = make_link(), *track = make_link(), *nil_mode = make_link();
        add(def, NULL, &mock_main_rl_obj, mode_default);
        add(common, NULL, &mock_main_rl_obj, mode_common);
        add(track, NULL, &mock_main_rl_obj, mode_tracking);
        add(nil_mode, NULL, &mock_main_rl_obj, NULL);
        static const struct { void *mode; unsigned fires; } turns[] = {
            {mode_tracking_copy, 3}, {mode_default, 3}, {NULL, 4},
        };
        for (unsigned t = 0; t < 3; t++) {
            mock_target_fires = 0;
            mock_current_mode = turns[t].mode;
            mock_mono_ns += 16666667;
            mock_mach_ticks = (uint64_t)mock_mono_ns;
            lsk_cadisplay_snapshot_pulse(16666667);
            CHECK_EQ_LL(mock_pump_main_queue(), 1);
            CHECK_EQ_LL(mock_target_fires, any_mode ? 4 : turns[t].fires);
            CHECK_EQ_LL(mock_mode_copies, 0); /* the copied mode is released */
        }
        /* vsync engine: a default-mode link skipped during tracking is
         * queued again by the next tick and fires once tracking ends. */
        mock_target_fires = 0;
        mock_current_mode = mode_tracking;
        tick_once();
        CHECK_EQ_LL(mock_pump_main_queue(), 4);
        CHECK_EQ_LL(mock_target_fires, any_mode ? 4 : 3);
        mock_current_mode = mode_default;
        tick_once();
        CHECK_EQ_LL(mock_pump_main_queue(), 4);
        CHECK_EQ_LL(mock_target_fires, any_mode ? 8 : 6);
        CHECK_EQ_LL(mock_mode_copies, 0);
        mock_current_mode = NULL;
        inv(def, NULL);
        inv(common, NULL);
        inv(track, NULL);
        inv(nil_mode, NULL);
        mock_common_modes = &mock_common_modes_tok;
        mock_cf_enabled = 0;
    }
}

/* A blocked main queue holds one callback per link, not one per tick. When
 * main drains, the callback sees the newest vsync slot and its successor. */
static void test_vsync_backlog_coalesced(void) {
    test_setup();
    CHECK_EQ_LL(cadisplay_link_install_hooks(), 0);
    add_fn add = (add_fn)cadisplay_link_test_imp("addToRunLoop:forMode:", 0);
    double_getter_fn ts = (double_getter_fn)cadisplay_link_test_imp("timestamp", 0);
    double_getter_fn target = (double_getter_fn)cadisplay_link_test_imp("targetTimestamp", 0);
    void *link = make_link();
    add(link, NULL, NULL, NULL);
    for (int i = 0; i < 10; i++) tick_once();
    CHECK_EQ_LL(mock_pending_n, 1);
    int64_t last_slot = mock_mono_ns;
    mock_mono_ns += 5000000; /* main drains 5 ms after the last slot */
    mock_mach_ticks = (uint64_t)mock_mono_ns;
    CHECK_EQ_LL(mock_pump_main_queue(), 1);
    CHECK_EQ_LL(mock_target_fires, 1);
    CHECK_NEAR_DBL(ts(link, NULL), last_slot * 1e-9, 1e-9);
    CHECK_NEAR_DBL(target(link, NULL), (last_slot + 1000000000 / 60) * 1e-9, 1e-9);
    tick_once();
    CHECK_EQ_LL(mock_pump_main_queue(), 1);
    CHECK_EQ_LL(mock_target_fires, 2);
}

/* The pump passes its CLOCK_MONOTONIC slot deadline: a late wake-up is
 * stamped with the newest slot on that grid, never the wake time. */
static void test_snapshot_slot_stamp(void) {
    const int64_t period = 16666667;
    test_setup();
    CHECK_EQ_LL(cadisplay_link_install_hooks(), 0);
    add_fn add = (add_fn)cadisplay_link_test_imp("addToRunLoop:forMode:", 0);
    double_getter_fn ts = (double_getter_fn)cadisplay_link_test_imp("timestamp", 0);
    void *link = make_link();
    add(link, NULL, NULL, NULL);
    /* Mach runs 3 s ahead of CLOCK_MONOTONIC: the stamp stays in Mach time. */
    int64_t slot = 2000000000;
    mock_mono_ns = slot + 3000000;
    mock_mach_ticks = (uint64_t)(mock_mono_ns + 3000000000LL);
    lsk_cadisplay_snapshot_pulse_at(period, slot);
    CHECK_EQ_LL(mock_pump_main_queue(), 1);
    CHECK_NEAR_DBL(ts(link, NULL), (slot + 3000000000LL) * 1e-9, 1e-9);
    /* 1.5 periods late: the newest grid slot is slot + 2 periods. */
    slot += period;
    mock_mono_ns = slot + period + period / 2;
    mock_mach_ticks = (uint64_t)(mock_mono_ns + 3000000000LL);
    lsk_cadisplay_snapshot_pulse_at(period, slot);
    CHECK_EQ_LL(mock_pump_main_queue(), 1);
    CHECK_NEAR_DBL(ts(link, NULL), (slot + period + 3000000000LL) * 1e-9, 1e-9);
    CHECK_EQ_LL(mock_target_fires, 2);
}

/* Diagnostic mode: drive the two production tick entry points with an ideal
 * 60 Hz pulse. Leave the secondary run loop runnable while delaying main.
 * Count what the target actually sees; no renderer or panel is simulated. */
static const int64_t probe_epoch = 1000000000;
static const int64_t probe_period = 1000000000 / 60;
static struct {
    void *ui;
    double_getter_fn timestamp;
    unsigned ui_calls, js_calls, repeated_ui_stamps;
    int64_t previous_stamp, max_phase_error;
} probe;

static void pacing_probe_fire(void *link) {
    if (link != probe.ui) {
        probe.js_calls++;
        return;
    }
    probe.ui_calls++;
    int64_t stamp = (int64_t)(probe.timestamp(link, NULL) * 1e9 + 0.5);
    if (stamp == probe.previous_stamp) probe.repeated_ui_stamps++;
    probe.previous_stamp = stamp;
    int64_t phase = llabs(stamp - probe_epoch) % probe_period;
    if (phase > probe_period / 2) phase = probe_period - phase;
    if (phase > probe.max_phase_error) probe.max_phase_error = phase;
}

static void pacing_probe_case(int use_pump, unsigned drain_every, int64_t delay_ns) {
    test_setup();
    mock_cf_enabled = 1;
    mock_cf_src_n = 0;
    CHECK_EQ_LL(cadisplay_link_install_hooks(), 0);
    add_fn add = (add_fn)cadisplay_link_test_imp("addToRunLoop:forMode:", 0);
    memset(&probe, 0, sizeof(probe));
    probe.timestamp = (double_getter_fn)cadisplay_link_test_imp("timestamp", 0);
    probe.ui = make_link();
    add(probe.ui, NULL, &mock_main_rl_obj, NULL);
    add(make_link(), NULL, &mock_js_rl_obj, NULL);
    mock_on_fire = pacing_probe_fire;
    unsigned queue_peak = 0, ui_turns = 0;
    for (unsigned slot = 1; slot <= 60; slot++) {
        mock_mono_ns = probe_epoch + slot * probe_period;
        mock_mach_ticks = (uint64_t)mock_mono_ns;
        if (use_pump) lsk_cadisplay_snapshot_pulse(probe_period);
        else lsk_cadisplay_vsync_tick((uint64_t)mock_mono_ns);
        mock_run_js_loop();
        if (mock_pending_n > queue_peak) queue_peak = mock_pending_n;
        if (slot % drain_every) continue;
        mock_mono_ns += delay_ns;
        mock_mach_ticks = (uint64_t)mock_mono_ns;
        unsigned before = probe.ui_calls;
        mock_pump_main_queue();
        if (probe.ui_calls > before) ui_turns++;
        mock_run_js_loop();
    }
    printf("%-5s %5u %6.1f %8u %8u %8u %8u %12u %13.3f\n",
           use_pump ? "pump" : "vsync", drain_every, delay_ns / 1e6,
           queue_peak, probe.ui_calls, ui_turns, probe.js_calls,
           probe.repeated_ui_stamps, probe.max_phase_error / 1e6);
    /* A healthy path coalesces UI calls on main, without changing its
     * frame timestamps or holding a runnable secondary loop hostage. */
    CHECK_EQ_LL(probe.js_calls, 60);
    CHECK_EQ_LL(probe.ui_calls, 60 / drain_every);
    CHECK_EQ_LL(probe.repeated_ui_stamps, 0);
    CHECK(probe.max_phase_error <= 1);
    cadisplay_shutdown();
    mock_cf_enabled = 0;
}

int main(int argc, char **argv) {
    if (argc == 2 && streq(argv[1], "--pacing-probe")) {
        puts("path  drain  +ms   queue_pk ui_calls ui_turns js_calls   dup_ui_ts  max_phase_ms");
        pacing_probe_case(1, 1, 0);
        pacing_probe_case(1, 1, 8000000);
        pacing_probe_case(1, 4, 8000000);
        pacing_probe_case(1, 60, 8000000);
        pacing_probe_case(0, 60, 8000000);
        return g_failures ? 1 : 0;
    }
    if (argc != 1) {
        fprintf(stderr, "usage: %s [--pacing-probe]\n", argv[0]);
        return 2;
    }
    test_has_display();
    test_real_factory_faults();
    test_install_and_factory();
    test_firing();
    test_rate_pause_invalidate();
    test_stale_fire_dropped();
    test_table_full();
    test_frame_rate_range();
    test_frame_rate_range_edge_cases();
    test_main_runloop_mode_gate();
    test_vsync_backlog_coalesced();
    test_snapshot_slot_stamp();
    test_clock_24mhz();
    test_snapshot_clock();
    test_snapshot_mach_domain();
    test_snapshot_sparse_registrations();
    test_snapshot_60hz_pacing();
    test_snapshot_reentrant_callback();
    test_missing_symbol();
    test_scroll_link_timestamps();
    test_kill_switch();
    test_initial_screen_configuration();
    test_early_screen_repaired();
    test_runloop_retains_link_mrc();
    test_model_time_without_links();
    test_fbs_monitor_fallback();
    test_fbs_monitor_with_display();
    test_fbs_monitor_absent();
    test_nonmain_runloop_link();
    test_nonmain_runloop_without_cf();
    test_multimode_runloop_registration();
    test_concurrent_create_fire_invalidate_stress();
    if (g_failures == 0) {
        printf("cadisplaylink_test: all %d checks passed\n", g_checks);
        return 0;
    }
    printf("cadisplaylink_test: %d failures out of %d checks\n", g_failures, g_checks);
    return 1;
}
