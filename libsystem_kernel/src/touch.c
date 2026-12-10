/*
 * touch.c - Presenter touch reader and UIKit IOHIDEvent injector.
 *
 * Activated when IOSWINE_TOUCH=1 or IOSWINE_TOUCH_SELFTEST=1 (and IOSWINE_SNAPSHOT=1).
 * Reads ISWS_MSG_TOUCH events from the @ioswine-surface connection (via
 * present.c), normalizes client-pixel coordinates to [0,1], and delivers FIFO
 * phases on the main CFRunLoop, batching overdue motion. touch_inject() builds an
 * IOHIDEvent digitizer collection (Hand parent + Finger children) and
 * delivers it to UIKit.
 *
 * Delivery routes (the 019 device tests ruled out route A alone):
 *   D (default, 020): the 052 combined path. -[UIEventFetcher
 *      _receiveHIDEventInternal:] is called directly on the main thread
 *      (synchronously, no fetch-thread hop), then the dispatcher's
 *      main-runloop source is signalled and the main runloop woken, then
 *      drainEventsIntoEnvironment: and processEventQueue(env, 4) are
 *      called directly. If no -[UIApplication sendEvent:] delivery is
 *      observed for this event, route C runs as a fallback for the same
 *      phase. IOSWINE_TOUCH_INTERNAL=1 selects this same path (the old
 *      route B name is kept as an alias so old devq lines still work).
 *   A (IOSWINE_TOUCH_QUEUE=1): -[UIEventFetcher _receiveHIDEvent:] -
 *      the thread-safe wrapper: it retains the event and performs the
 *      block onto the com.apple.uikit.eventfetch-thread, which runs
 *      _receiveHIDEventInternal:, signals the dispatcher, and the main
 *      runloop source drains into the environment. Kept only for A/B
 *      comparison. DEAD ON DEVICE (019 round 1): every event logged
 *      "queued via _receiveHIDEvent:" and "queue filtered=0 raw=-" and
 *      nothing ever reached sendEvent:, because the fetch-thread block
 *      never runs in this environment (no HID source feeds that
 *      thread's runloop) and the drain never happens.
 *   C (IOSWINE_TOUCH_DIRECT=1, fallback): synthesize a UITouchesEvent
 *      from UITouch objects and call -[UIApplication sendEvent:] directly,
 *      bypassing the HID layer and the _UIEventDeferringManager entirely.
 *      Also the fallback of route D when the HID chain drops an event.
 *      021 lane 04: the touch state (phase, location, timestamp, tap
 *      count) is written through the setters when they respond, and
 *      straight into the UITouch ivars when they do not, so UIControl
 *      begin/continue/endTracking: runs and fires the action itself.
 *      The old interim TouchUpInside hack is behind
 *      IOSWINE_TOUCH_TAP_HACK=1 (default off): with real tracking it
 *      would double-fire every tap.
 *
 * Coordinate rule (the attempt-2 bug): IOHIDEvent digitizer coordinates
 * are NORMALIZED [0,1]; UIKit multiplies by the screen size when it builds
 * a UITouch. touch.c used to pass window points (107, 791) to the event
 * constructors, which put the touch far outside every view. The event
 * constructors now receive normalized coordinates; the "[touch] down x=.."
 * log line still prints window points for humans.
 *
 * Diagnostic logging with IOSWINE_TOUCH_TRACE=1. Trace hooks (installed
 * only in trace mode) wrap -[UIEventFetcher drainEventsIntoEnvironment:],
 * -[UIEventDispatcher eventFetcherDidReceiveEvents:], -[UIApplication
 * sendEvent:] and -[UIWindow sendEvent:] and log each stage, plus the
 * _incomingHIDEventsFiltered queue count, so a device run names the exact
 * stage where an event stops.
 * Self-test with IOSWINE_TOUCH_SELFTEST=1 (after frame 20, tap Browse tab).
 *
 * Freestanding C11 for libsystem_kernel.dylib (arm64e, no libc beyond
 * <stdint.h>/<stddef.h>, no malloc, no __thread, no static fn-ptr tables).
 */
#include "touch.h"
#include "present.h"
#include "keyboard.h"
#include "snapshot.h"

void lsk_cadisplay_publish_model_time_now(void);

#ifdef TOUCH_HOST_TEST
/* Standalone touch tests do not need the renderer. */
__attribute__((weak)) void snapshot_request_interaction_frame(void) {}
__attribute__((weak)) void lsk_cadisplay_publish_model_time_now(void) {}
#endif

#ifndef TOUCH_HOST_TEST
#include "linux.h"
extern const char *lsk_getenv(const char *name);
extern uint64_t mach_absolute_time(void);
#endif

/* ------------------------------------------------------------------ */
/* Constants                                                          */
/* ------------------------------------------------------------------ */

#define TOUCH_DEFAULT_WIN_W     393.0
#define TOUCH_DEFAULT_WIN_H     852.0
#define TOUCH_RING_LEN          256u
#define TOUCH_MOVE_HISTORY      4u /* retain two acquisition and two velocity samples per queued run */
#define TOUCH_POLL_TIMEOUT_MS   50
#define TOUCH_MAX_REPLAY_NS     250000000LL
#define TOUCH_CANCEL_ALL        UINT32_MAX /* internal FIFO barrier, never a wire action */
#define TOUCH_KEYBOARD_EVENT    (UINT32_MAX - 1u)

/* Route C has no UIKit digitizer dispatcher to classify successive taps.
 * Bound both the lift-to-down interval and the contact itself. Distances
 * are in the hit window's points, independent of presenter pixel density. */
#define TOUCH_TAP_GAP_NS        350000000LL
#define TOUCH_TAP_HOLD_NS       300000000LL
/* Successive taps of one multi-tap may land 45 pt apart (UIKit's
 * multi-tap distance); a held press stays a press within 10 pt (the
 * UILongPressGestureRecognizer allowableMovement default). */
#define TOUCH_MULTITAP_SLOP_PT  45.0
#define TOUCH_TAP_SLOP_PT       10.0

/* IOKit / IOHIDFamily constants */
#define TOUCH_TRANSDUCER_FINGER 2u
#define TOUCH_TRANSDUCER_HAND   3u

/* IOHIDDigitizerEventMask bits */
#define TOUCH_MASK_RANGE        0x1u
#define TOUCH_MASK_TOUCH        0x2u
#define TOUCH_MASK_POSITION     0x4u
#define TOUCH_MASK_CANCEL       0x80u

/* Options and field IDs */
#define TOUCH_OPT_COLLECTION    0x00002u
#define TOUCH_OPT_DISP_INTEG    0x80000u
#define TOUCH_FIELD_CONTEXT_ID  0xb0005u /* [guess] see the 23G90 touch pipeline */
#define TOUCH_FIELD_DISP_INTEG  0xb0019u /* [guess] see the 23G90 touch pipeline */
#define TOUCH_FIELD_MAJOR_RADIUS 0xb0014u
#define TOUCH_FIELD_MINOR_RADIUS 0xb0015u
/* Sender ID used only when IOSWINE_TOUCH_SENDER_ID=magic. It is a
 * per-device IORegistry entry ID copied from vphoned docs, not this
 * device's digitizer ID; the default sender ID is the key window's
 * _contextId instead (see touch_choose_sender_id). */
#define TOUCH_SENDER_ID_MAGIC   0x8000000817319a7eULL

/* UITouchPhase values (UITouchPhaseBegan=0, Moved=1, Stationary=2,
 * Ended=3, Cancelled=4). */
#define TOUCH_PHASE_BEGAN       0
#define TOUCH_PHASE_MOVED       1
#define TOUCH_PHASE_STATIONARY  2
#define TOUCH_PHASE_ENDED       3
#define TOUCH_PHASE_CANCELLED   4

/* Pinned 23G90 cache addresses.
 * TOUCH_PROCESS_EVENT_QUEUE_ADDR is the 052 address for
 * -[UIEventEnvironment processEventQueue:]; the combined route calls it
 * directly after the drain, which is the step route B was missing. */
#define TOUCH_RECEIVE_INTERNAL_ADDR 0x1891353b0ULL
#define TOUCH_DRAIN_EVENTS_ADDR     0x18a4c3b70ULL
#define TOUCH_PROCESS_EVENT_QUEUE_ADDR 0x18921f274ULL
#define TOUCH_REHIT_TEST_ADDR          0x18ab2f4b8ULL
#define TOUCH_SET_BASIC_PROPERTIES_ADDR 0x1896dc590ULL

/* dyld4::gAPIs in libdyld (__TPRO_CONST), pinned 23G90 cache (same as snapshot.c) */
#define TOUCH_GAPIS_ADDR        0x1ec954040ULL
#define TOUCH_GAPIS_OBJ_DISC    0x63faULL
#define TOUCH_SLOT_DLOPEN       13ULL
#define TOUCH_DIV_DLOPEN        0xbf31ULL
#define TOUCH_SLOT_DLSYM        16ULL
#define TOUCH_DIV_DLSYM         0x839dULL

/* ------------------------------------------------------------------ */
/* Runtime state (zero-initialized in .bss)                           */
/* ------------------------------------------------------------------ */

#ifdef TOUCH_HOST_TEST
static const touch_test_ops_t *g_test_ops;
#endif

typedef void (*send_event_fn)(void *self, void *cmd, void *event);

typedef struct {
    int dispatch_resolved;
    void *dispatch_main_q;
    void (*dispatch_async_f)(void *queue, void *ctx, void (*work)(void *));
    int (*pthread_create)(void *thread, const void *attr,
                          void *(*start_routine)(void *), void *arg);

    int inject_resolved;
    void *(*objc_getClass)(const char *name);
    void *(*sel_registerName)(const char *name);
    void *objc_msgSend;
    void *(*objc_autoreleasePoolPush)(void);
    void (*objc_autoreleasePoolPop)(void *pool);

    void *(*object_getClass)(void *obj);
    void *(*class_getInstanceMethod)(void *cls, void *sel);
    void *(*method_setImplementation)(void *m, void *imp);
    void *(*class_getInstanceVariable)(void *cls, const char *name);
    long (*ivar_getOffset)(void *iv);
    void *(*object_setIvar)(void *obj, void *iv, void *value);

    void (*receive_internal)(void *fetcher, void *event);
    void (*drain_events)(void *fetcher, void *environment);
    /* Direct -[UIEventEnvironment processEventQueue:] (limit 4, as in
     * 052). Called by the combined route after the drain; this is the
     * step that actually dispatches queued events to sendEvent:. */
    void (*process_event_queue)(void *environment, uint32_t limit);
    /* objc_direct: (self, event, constrainToCurrentWindow), no _cmd. */
    void *(*rehit_test)(void *touch, void *event, uint8_t constrain);
    void (*set_basic_properties)(void *touch, void *screen, void *hand, void *finger);

    /* BackBoardServices digitizer-info setter (WebKit HIDEventGenerator /
     * Chromium shape): stamps the context id onto the event the way
     * backboardd does. Restored in 020 lane 02; 019 dropped it for a
     * guessed IOHID field (0xb0005) and the event carried no valid
     * context id. Signature per WebKit/Chromium: last arg is float. */
    void (*BKSHIDEventSetDigitizerInfo)(
        void *event, uint32_t contextID,
        uint8_t systemGesturesPossible, uint8_t systemGestureStateChange,
        void *displayUUID, double initialTouchTimestamp, float maximumForce);

    void (*CFRunLoopSourceSignal)(void *source);
    void (*CFRunLoopWakeUp)(void *rl);
    void *(*CFRunLoopGetMain)(void);
    double (*CFAbsoluteTimeGetCurrent)(void);
    void (*CFRunLoopTimerSetNextFireDate)(void *, double);
    double (*CFDateGetAbsoluteTime)(void *);
    void *(*CFRunLoopTimerCreate)(void *, double, double, unsigned long, long,
                                  void (*)(void *, void *), void *);
    void (*CFRunLoopAddTimer)(void *, void *, void *);

    void *(*IOHIDEventCreateDigitizerEvent)(
        void *allocator, uint64_t timestamp, uint32_t transducerType,
        uint32_t index, uint32_t identity, uint32_t eventMask, uint32_t buttonMask,
        double x, double y, double z, double tipPressure, double twist,
        uint32_t range, uint32_t touch, uint32_t options);
    void *(*IOHIDEventCreateDigitizerFingerEvent)(
        void *allocator, uint64_t timestamp, uint32_t index, uint32_t identity,
        uint32_t eventMask, double x, double y, double z,
        double tipPressure, double twist,
        uint32_t range, uint32_t touch, uint32_t options);
    void (*IOHIDEventAppendEvent)(void *parent, void *child, uint32_t options);
    void (*IOHIDEventSetIntegerValue)(void *event, uint32_t field, int64_t value);
    void (*IOHIDEventSetFloatValue)(void *event, uint32_t field, double value);
    void (*IOHIDEventSetSenderID)(void *event, uint64_t senderID);
    void (*CFRelease)(void *cf);

    void *sel_respondsToSelector;
    void *sel_sharedApplication;
    void *sel_eventFetcher;
    void *sel_receiveHIDEvent;
    void *sel_keyWindow;
    void *sel_windows;
    void *sel_count;
    void *sel_objectAtIndex;
    void *sel_connectedScenes;
    void *sel_allObjects;
    void *sel_rootViewController;
    void *sel_tabBarController;
    void *sel_selectedIndex;
    void *sel_viewControllers;
    void *sel_childViewControllers;
    void *sel_allTouches;
    void *sel_sendEvent;
    void *sel_contextId;
    void *sel_layer;
    void *sel_context;
    void *sel_layerContextId;
    void *sel_window;
    void *sel_view;
    void *sel_hitTest;
    void *sel_setWindow;
    void *sel_setView;
    void *sel_phase;
    void *sel_setPhase;
    void *sel_setTimestamp;
    void *sel_setTapCount;
    void *sel_tapCount;
    void *sel_setLocationInWindow;
    void *sel_setHidEvent;
    void *sel_setIsFirstTouchForView;
    void *sel_setInitialTouchTimestamp;
    void *sel_setTouchesPriv;
    void *sel_setTouches;
    void *sel_setWithObject;
    void *sel_setWithObjectsCount;
    void *sel_alloc;
    void *sel_init;
    void *sel_drainEvents;
    void *sel_dispatcherReceived;
    void *sel_setEventTimestamp;
    void *sel_touchesEvent;
    void *sel_touchesEventForWindow;
    void *sel_screen;
    void *sel_clearTouches;
    void *sel_addTouch;
    void *sel_removeTouch;
    void *sel_containsObject;
    void *sel_setEventHID;
    const char *(*object_getClassName)(void *);
    const char *(*sel_getName)(void *);
    void *(*objc_storeWeak)(void **, void *);
    void *(*objc_loadWeak)(void **);
    void *switch_class, *sel_isKind, *sel_isOn;
} touch_syms_t;

typedef struct {
    uint32_t action;
    uint32_t pointer_id;
    uint32_t pointer_count;
    double norm_x;
    double norm_y;
    int64_t timestamp_ns;
} touch_slot_t;

typedef struct {
    uint8_t active;
    unsigned long tap_count; /* fixed at direct Began, even if this contact later drags */
    double wx;
    double wy;
    double nx; /* normalized [0,1] x, the value the HID event carries */
    double ny; /* normalized [0,1] y, the value the HID event carries */
} touch_finger_t;

static touch_syms_t g_tsyms;
static touch_finger_t g_fingers[ISWS_MAX_POINTERS];
/* All fingers in a gesture share one wire -> Mach clock translation. */
static struct { int64_t wire_ns; uint64_t ticks, last_ticks; } g_event_clock;
/* One spare entry for a focus/disconnect barrier, even under backpressure. */
static struct {
    volatile int lock;
    touch_slot_t slots[TOUCH_RING_LEN + 1];
    unsigned head, count;
    int starting, delivering, expired_in_nested_loop;
    void *loop, *common_modes, *timer;
    struct {
        int64_t wire_ns;
        uint64_t main_ticks, press_ticks;
        double press_delay_ns;
        double origin_x, origin_y;
    } down[ISWS_MAX_POINTERS];
} g_delivery;
static int g_started;
static int64_t g_reader_start_ns;
static int g_logged_missing_fetcher;
static int g_logged_missing_syms;

static int g_touch_trace;
static int g_touch_selftest;
static int g_touch_direct;
static int g_touch_tap_hack; /* IOSWINE_TOUCH_TAP_HACK=1: interim TouchUpInside hack, default off (021 lane 04) */
static int g_touch_internal;
static int g_touch_queue; /* IOSWINE_TOUCH_QUEUE=1: old route A, for A/B only */
static int g_sender_override;
static uint64_t g_sender_override_value;
/* Context-id override (020 lane 02): IOSWINE_TOUCH_CTX_ID forces the
 * context id stamped on the HID event (decimal or 0x-hex, parsed by
 * touch_parse_u64); IOSWINE_TOUCH_CTX_FIELD=1 also writes the guessed
 * 0xb0005 field (default off, see touch_resolve_context_id). */
static int g_ctx_override;
static uint64_t g_ctx_override_value;
static int g_ctx_field;
static int g_ctx_logged;
static uint32_t g_ctx_last_logged;
static int g_sendevent_hooked;
static int g_pipeline_hooks_installed;
static int g_selftest_done;
static send_event_fn g_sendEvent_orig;

/* Deliveries of -[UIApplication sendEvent:] observed through the
 * hook, counted whether or not tracing is on (the hook is installed
 * whenever tracing or the selftest is on). The selftest reports this
 * count next to the tab index: it is the end-to-end proof that a
 * synthesized tap reached sendEvent:, independent of which tab the
 * app shows (lane 01 owns the UIKit pipeline behind it). */
static uint64_t g_sendevent_count;

/* MOVE log sampling (F10): the first MOVE after a DOWN logs, then
 * every 16th MOVE. DOWN/UP/CANCEL always log. */
static uint32_t g_move_log_n;

/* Drop counters (F9). Read on host via touch_test_drop_counts();
 * on device they are visible only through the trace-gated ring-full
 * line in enqueue_touch_for_main(). */
static uint64_t g_drop_ring_full;
static uint64_t g_drop_invalid;
static uint64_t g_drop_stale;
static uint64_t g_cancel_all_sent;

/* Last accepted wire timestamp per pointer for the stale-event guard.
 * touch_sample_ticks maps intervals, never the Linux epoch, to HID ticks. */
static int64_t g_last_wire_ts[ISWS_MAX_POINTERS];
static uint8_t g_wire_ts_set[ISWS_MAX_POINTERS];

/* Reader-thread disconnect tracking (F7). */
static int g_reader_was_connected;

/* Orig IMPs for the trace hooks (chained, never dropped). */
typedef void (*drain_fn)(void *self, void *cmd, void *env);
typedef void (*dispatcher_received_fn)(void *self, void *cmd, void *arg);
static drain_fn g_drain_orig;
static dispatcher_received_fn g_dispatcher_received_orig;
static send_event_fn g_window_sendEvent_orig;
typedef uint8_t (*app_action_fn)(void *, void *, void *, void *, void *, void *);
static app_action_fn g_app_action_orig;
static void (*g_press_elapsed_orig)(void *, void *, void *);

/* Only on the main queue, and only in touch trace mode. Do not keep a
 * SwiftUI representable alive after navigation or message a recycled view. */
static struct {
    void *weak;
    unsigned frames_left;
} g_switch_trace[ISWS_MAX_POINTERS];
static uint64_t g_trace_frame;

/* Each slot owns the UITouch alloc/init reference independently of the
 * event's touch set, which UIKit may clear between phases. */
static void *g_direct_touches[ISWS_MAX_POINTERS];
static uint64_t g_direct_touch_count;
/* Last location set for each direct-path pointer, in window points.
 * The ivar fallback for _previousLocationInWindow needs it: with
 * resetPrevious=NO the previous location is the old current one, and
 * the touch object is the only other place it lives. */
static double g_direct_prev_x[ISWS_MAX_POINTERS];
static double g_direct_prev_y[ISWS_MAX_POINTERS];

static volatile int g_win_lock;
static int g_win_size_set;
static double g_win_w;
static double g_win_h;

/* ------------------------------------------------------------------ */
/* Freestanding helpers                                               */
/* ------------------------------------------------------------------ */

static size_t touch_strlen(const char *s) {
    size_t n = 0;
    if (!s) return 0;
    while (s[n]) n++;
    return n;
}

#ifdef TOUCH_HOST_TEST
static void touch_memset(void *dst, int v, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    for (size_t i = 0; i < n; i++) d[i] = (uint8_t)v;
}
#endif

static int is_finite_f32(float v) {
    union {
        float f;
        uint32_t u;
    } x;
    x.f = v;
    return ((x.u >> 23) & 0xffu) != 0xffu;
}

static int is_finite_f64(double v) {
    union {
        double d;
        uint64_t u;
    } x;
    x.d = v;
    return ((x.u >> 52) & 0x7ffu) != 0x7ffu;
}

static const char *touch_getenv(const char *name) {
#ifdef TOUCH_HOST_TEST
    if (g_test_ops && g_test_ops->getenv_fn) return g_test_ops->getenv_fn(name);
    return NULL;
#else
    return lsk_getenv(name);
#endif
}

static void touch_log_write(const char *buf, size_t len) {
    if (!buf || len == 0) return;
#ifdef TOUCH_HOST_TEST
    if (g_test_ops && g_test_ops->log_fn) {
        g_test_ops->log_fn(buf, len);
    }
#else
    sys_write(2, buf, len);
#endif
}

static void touch_log_str(const char *s) {
    touch_log_write(s, touch_strlen(s));
}

static size_t fmt_u64(char *out, uint64_t val) {
    char tmp[24];
    size_t n = 0;
    if (val == 0) {
        out[0] = '0';
        return 1;
    }
    while (val > 0 && n < sizeof(tmp)) {
        tmp[n++] = (char)('0' + (val % 10));
        val /= 10;
    }
    for (size_t i = 0; i < n; i++) {
        out[i] = tmp[n - 1 - i];
    }
    return n;
}

/* Format a double as milli-units (x1000, rounded) with a sign, e.g.
 * "-1234" for -1.234. Used by trace lines that print window points. */
static size_t fmt_milli(char *out, double v) {
    size_t n = 0;
    uint64_t mag;
    if (v < 0.0) {
        out[n++] = '-';
        mag = (uint64_t)(-v * 1000.0 + 0.5);
    } else {
        mag = (uint64_t)(v * 1000.0 + 0.5);
    }
    return n + fmt_u64(out + n, mag);
}

static void touch_log_event(uint32_t action, uint32_t pointer_id,
                            double wx, double wy) {
    char buf[96];
    size_t pos = 0;
    const char *prefix = "[touch] ";
    const char *act = "unknown";
    int64_t ix = (int64_t)(wx + (wx >= 0.0 ? 0.5 : -0.5));
    int64_t iy = (int64_t)(wy + (wy >= 0.0 ? 0.5 : -0.5));

    if (!g_touch_trace) return;

    /* MOVE log sampling (F10): log the first MOVE after a DOWN, then
     * every 16th MOVE. A drag at 60 Hz used to emit 60 lines a
     * second. DOWN/UP/CANCEL always log in trace mode. */
    if (action == ISWS_TOUCH_MOVE) {
        if ((g_move_log_n % 16u) != 0) {
            g_move_log_n++;
            return;
        }
        g_move_log_n++;
    } else if (action == ISWS_TOUCH_DOWN) {
        g_move_log_n = 0;
    }

    if (action == ISWS_TOUCH_DOWN) act = "down";
    else if (action == ISWS_TOUCH_MOVE) act = "move";
    else if (action == ISWS_TOUCH_UP) act = "up";
    else if (action == ISWS_TOUCH_CANCEL) act = "cancel";

    for (size_t i = 0; prefix[i]; i++) buf[pos++] = prefix[i];
    for (size_t i = 0; act[i]; i++) buf[pos++] = act[i];

    {
        const char *xs = " x=";
        for (size_t i = 0; xs[i]; i++) buf[pos++] = xs[i];
    }
    if (ix < 0) {
        buf[pos++] = '-';
        ix = -ix;
    }
    pos += fmt_u64(buf + pos, (uint64_t)ix);

    {
        const char *ys = " y=";
        for (size_t i = 0; ys[i]; i++) buf[pos++] = ys[i];
    }
    if (iy < 0) {
        buf[pos++] = '-';
        iy = -iy;
    }
    pos += fmt_u64(buf + pos, (uint64_t)iy);

    {
        const char *ids = " id=";
        for (size_t i = 0; ids[i]; i++) buf[pos++] = ids[i];
    }
    pos += fmt_u64(buf + pos, (uint64_t)pointer_id);
    buf[pos++] = '\n';
    touch_log_write(buf, pos);
}

/* Trace-gated detail line for one injected phase: normalized coords
 * in milli-units (0..1000), pointer id, and the wire timestamp that
 * arrived with the message. Emitted once per injected event, next to
 * the stage lines ([touch] fetcher thread present?, internal receive,
 * source signalled, sendEvent: reached). Together with the base
 * [touch] down/move/up/cancel line, which stays byte-identical, this
 * gives one diagnosable line per phase and per pipeline stage. */
static void touch_log_detail(uint32_t action, uint32_t pointer_id,
                             double norm_x, double norm_y,
                             int64_t wire_ts) {
    char buf[128];
    size_t pos = 0;
    const char *act = "unknown";
    uint64_t nx_milli = (uint64_t)(norm_x * 1000.0 + 0.5);
    uint64_t ny_milli = (uint64_t)(norm_y * 1000.0 + 0.5);
    if (action == ISWS_TOUCH_DOWN) act = "down";
    else if (action == ISWS_TOUCH_MOVE) act = "move";
    else if (action == ISWS_TOUCH_UP) act = "up";
    else if (action == ISWS_TOUCH_CANCEL) act = "cancel";

    {
        const char *p = "[touch] hid-built ";
        for (size_t i = 0; p[i]; i++) buf[pos++] = p[i];
    }
    for (size_t i = 0; act[i]; i++) buf[pos++] = act[i];
    {
        const char *p = " nx=";
        for (size_t i = 0; p[i]; i++) buf[pos++] = p[i];
    }
    pos += fmt_u64(buf + pos, nx_milli);
    {
        const char *p = " ny=";
        for (size_t i = 0; p[i]; i++) buf[pos++] = p[i];
    }
    pos += fmt_u64(buf + pos, ny_milli);
    {
        const char *p = " id=";
        for (size_t i = 0; p[i]; i++) buf[pos++] = p[i];
    }
    pos += fmt_u64(buf + pos, (uint64_t)pointer_id);
    {
        const char *p = " wire_ts=";
        for (size_t i = 0; p[i]; i++) buf[pos++] = p[i];
    }
    if (wire_ts < 0) {
        uint64_t mag = (uint64_t)(-(wire_ts + 1)) + 1u;
        buf[pos++] = '-';
        pos += fmt_u64(buf + pos, mag);
    } else {
        pos += fmt_u64(buf + pos, (uint64_t)wire_ts);
    }
    buf[pos++] = '\n';
    touch_log_write(buf, pos);
}

static uint64_t touch_mach_abs_time(void) {
#ifdef TOUCH_HOST_TEST
    if (g_test_ops && g_test_ops->mach_abs_time) return g_test_ops->mach_abs_time();
    return 1000000ULL;
#else
    return mach_absolute_time();
#endif
}

#ifndef TOUCH_HOST_TEST
static void sleep_ms_raw(int ms) {
    struct {
        long tv_sec;
        long tv_nsec;
    } ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    sys2(SYS_nanosleep, (long)&ts, 0);
}
#else
extern int usleep(unsigned int usec);
static void sleep_ms_raw(int ms) {
    if (ms > 0) usleep((unsigned int)ms * 1000);
}
#endif

static void touch_lock(volatile int *lock) {
    while (__atomic_exchange_n(lock, 1, __ATOMIC_ACQUIRE) != 0) {
        while (__atomic_load_n(lock, __ATOMIC_RELAXED) != 0) {
        }
    }
}

static void touch_unlock(volatile int *lock) {
    __atomic_store_n(lock, 0, __ATOMIC_RELEASE);
}

/* g_delivery.lock is held across CF timer calls, so contenders park on a
 * futex instead of spinning (0 = free, 1 = held, 2 = held with sleepers). */
#ifdef TOUCH_HOST_TEST
#include <sys/syscall.h>
extern long syscall(long number, ...);
#define touch_futex(addr, op, val) syscall(SYS_futex, (long)(addr), (long)(op), (long)(val), 0L)
#else
#define touch_futex(addr, op, val) sys4(SYS_futex, (long)(addr), (op), (val), 0)
#endif

static void touch_mutex_lock(volatile int *lock) {
    int expected = 0;
    if (__atomic_compare_exchange_n(lock, &expected, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return;
    while (__atomic_exchange_n(lock, 2, __ATOMIC_ACQUIRE) != 0) {
        touch_futex(lock, 128 /* FUTEX_WAIT_PRIVATE */, 2);
    }
}

static void touch_mutex_unlock(volatile int *lock) {
    if (__atomic_exchange_n(lock, 0, __ATOMIC_RELEASE) == 2) {
        touch_futex(lock, 129 /* FUTEX_WAKE_PRIVATE */, 1);
    }
}

/* ------------------------------------------------------------------ */
/* DSC dlsym / dlopen + arm64e PAC signing                            */
/* ------------------------------------------------------------------ */

static void *lsk_sign_fn(void *p) {
    if (!p) return NULL;
#if defined(__aarch64__) && !defined(TOUCH_HOST_TEST)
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

#if defined(__aarch64__) && !defined(TOUCH_HOST_TEST)
static __attribute__((noinline)) void *gapis_call2(uint64_t slot, uint64_t div,
                                                    uint64_t arg1, uint64_t arg2) {
    uint64_t obj = *(volatile uint64_t *)TOUCH_GAPIS_ADDR;
    if (!obj) return NULL;
    uint64_t vt = *(volatile uint64_t *)obj;
    uint64_t obj_div = (obj & 0x0000ffffffffffffULL) | (TOUCH_GAPIS_OBJ_DISC << 48);
    __asm__ volatile("autda %0, %1" : "+r"(vt) : "r"(obj_div));
    uint64_t slot_addr = vt + slot * 8ULL;
    uint64_t fn = *(volatile uint64_t *)slot_addr;
    uint64_t fn_div = (slot_addr & 0x0000ffffffffffffULL) | (div << 48);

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

static void *touch_dlsym(const char *name) {
    if (!name) return NULL;
#ifdef TOUCH_HOST_TEST
    if (g_test_ops && g_test_ops->dlsym_default) {
        return g_test_ops->dlsym_default(name);
    }
    return NULL;
#elif defined(__aarch64__)
    return gapis_call2(TOUCH_SLOT_DLSYM, TOUCH_DIV_DLSYM,
                       (uint64_t)(intptr_t)-2 /* RTLD_DEFAULT */, (uint64_t)name);
#else
    return NULL;
#endif
}

static void *touch_dlopen(const char *path) {
    if (!path) return NULL;
#ifdef TOUCH_HOST_TEST
    if (g_test_ops && g_test_ops->dlopen_fn) {
        return g_test_ops->dlopen_fn(path);
    }
    return NULL;
#elif defined(__aarch64__)
    return gapis_call2(TOUCH_SLOT_DLOPEN, TOUCH_DIV_DLOPEN,
                       (uint64_t)path, 1 /* RTLD_LAZY */);
#else
    return NULL;
#endif
}

/* ------------------------------------------------------------------ */
/* Symbol resolution                                                  */
/* ------------------------------------------------------------------ */

static int ensure_dispatch_syms(void) {
    if (g_tsyms.dispatch_resolved) {
        return (g_tsyms.dispatch_main_q && g_tsyms.dispatch_async_f &&
                g_tsyms.pthread_create) ? 0 : -1;
    }
    g_tsyms.dispatch_resolved = 1;
    g_tsyms.dispatch_main_q = touch_dlsym("_dispatch_main_q");
    g_tsyms.dispatch_async_f =
        (void (*)(void *, void *, void (*)(void *)))lsk_sign_fn(touch_dlsym("dispatch_async_f"));
    g_tsyms.pthread_create =
        (int (*)(void *, const void *, void *(*)(void *), void *))
        lsk_sign_fn(touch_dlsym("pthread_create"));
    return (g_tsyms.dispatch_main_q && g_tsyms.dispatch_async_f &&
            g_tsyms.pthread_create) ? 0 : -1;
}

static int ensure_inject_syms(void) {
    if (g_tsyms.inject_resolved) {
        return (g_tsyms.objc_getClass && g_tsyms.sel_registerName && g_tsyms.objc_msgSend &&
                g_tsyms.IOHIDEventCreateDigitizerEvent &&
                g_tsyms.IOHIDEventCreateDigitizerFingerEvent &&
                g_tsyms.IOHIDEventAppendEvent && g_tsyms.CFRelease) ? 0 : -1;
    }
    g_tsyms.inject_resolved = 1;

    g_tsyms.objc_getClass = (void *(*)(const char *))lsk_sign_fn(touch_dlsym("objc_getClass"));
    g_tsyms.sel_registerName = (void *(*)(const char *))lsk_sign_fn(touch_dlsym("sel_registerName"));
    g_tsyms.objc_msgSend = lsk_sign_fn(touch_dlsym("objc_msgSend"));
    g_tsyms.objc_autoreleasePoolPush =
        (void *(*)(void))lsk_sign_fn(touch_dlsym("objc_autoreleasePoolPush"));
    g_tsyms.objc_autoreleasePoolPop =
        (void (*)(void *))lsk_sign_fn(touch_dlsym("objc_autoreleasePoolPop"));

    g_tsyms.object_getClass = (void *(*)(void *))lsk_sign_fn(touch_dlsym("object_getClass"));
    g_tsyms.class_getInstanceMethod = (void *(*)(void *, void *))lsk_sign_fn(touch_dlsym("class_getInstanceMethod"));
    g_tsyms.method_setImplementation = (void *(*)(void *, void *))lsk_sign_fn(touch_dlsym("method_setImplementation"));
    g_tsyms.class_getInstanceVariable = (void *(*)(void *, const char *))lsk_sign_fn(touch_dlsym("class_getInstanceVariable"));
    g_tsyms.ivar_getOffset = (long (*)(void *))lsk_sign_fn(touch_dlsym("ivar_getOffset"));
    g_tsyms.object_setIvar = (void *(*)(void *, void *, void *))lsk_sign_fn(touch_dlsym("object_setIvar"));
    g_tsyms.objc_storeWeak = lsk_sign_fn(touch_dlsym("objc_storeWeak"));
    g_tsyms.objc_loadWeak = lsk_sign_fn(touch_dlsym("objc_loadWeak"));

    g_tsyms.CFRunLoopSourceSignal = (void (*)(void *))lsk_sign_fn(touch_dlsym("CFRunLoopSourceSignal"));

#ifndef TOUCH_HOST_TEST
    g_tsyms.receive_internal = (void (*)(void *, void *))lsk_sign_fn((void *)TOUCH_RECEIVE_INTERNAL_ADDR);
    g_tsyms.drain_events = (void (*)(void *, void *))lsk_sign_fn((void *)TOUCH_DRAIN_EVENTS_ADDR);
    g_tsyms.process_event_queue = (void (*)(void *, uint32_t))lsk_sign_fn((void *)TOUCH_PROCESS_EVENT_QUEUE_ADDR);
    /* Local, non-exported entries. Only bind them in the pinned unslid cache. */
    static const uint8_t uuid[16] = {
        0xf2, 0x16, 0xd3, 0xf4, 0x70, 0x64, 0x33, 0x59,
        0x88, 0x40, 0x41, 0xc1, 0xd1, 0xa2, 0xa7, 0x2e,
    };
    if (__builtin_memcmp((const void *)0x180000058ULL, uuid, sizeof(uuid)) == 0) {
        g_tsyms.rehit_test = lsk_sign_fn((void *)TOUCH_REHIT_TEST_ADDR);
        g_tsyms.set_basic_properties = lsk_sign_fn((void *)TOUCH_SET_BASIC_PROPERTIES_ADDR);
    }
#else
    g_tsyms.rehit_test = touch_dlsym("-[UITouch _rehitTestWithEvent:constrainingToCurrentWindow:]");
    g_tsyms.set_basic_properties = touch_dlsym("_UITouchSetBasicTouchPropertiesFromEvent");
    if (g_test_ops) {
        if (g_test_ops->receive_internal_fn) g_tsyms.receive_internal = g_test_ops->receive_internal_fn;
        if (g_test_ops->drain_events_fn) g_tsyms.drain_events = g_test_ops->drain_events_fn;
        if (g_test_ops->process_event_queue_fn) g_tsyms.process_event_queue = g_test_ops->process_event_queue_fn;
    }
#endif

    if (!g_tsyms.CFRelease) {
        void *release = touch_dlsym("CFRelease");
        if (!release) {
            touch_dlopen("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation");
            release = touch_dlsym("CFRelease");
        }
        g_tsyms.CFRelease = lsk_sign_fn(release);
    }
    void *create_dig = touch_dlsym("IOHIDEventCreateDigitizerEvent");
    if (!create_dig) {
        touch_dlopen("/System/Library/Frameworks/IOKit.framework/Versions/A/IOKit");
        create_dig = touch_dlsym("IOHIDEventCreateDigitizerEvent");
        if (!create_dig) {
            touch_dlopen("/System/Library/Frameworks/IOKit.framework/IOKit");
            create_dig = touch_dlsym("IOHIDEventCreateDigitizerEvent");
        }
    }
    g_tsyms.IOHIDEventCreateDigitizerEvent =
        (void *(*)(void *, uint64_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t,
                   double, double, double, double, double, uint32_t, uint32_t, uint32_t))
        lsk_sign_fn(create_dig);
    g_tsyms.IOHIDEventCreateDigitizerFingerEvent =
        (void *(*)(void *, uint64_t, uint32_t, uint32_t, uint32_t,
                   double, double, double, double, double,
                   uint32_t, uint32_t, uint32_t))
        lsk_sign_fn(touch_dlsym("IOHIDEventCreateDigitizerFingerEvent"));
    g_tsyms.IOHIDEventAppendEvent =
        (void (*)(void *, void *, uint32_t))lsk_sign_fn(touch_dlsym("IOHIDEventAppendEvent"));
    g_tsyms.IOHIDEventSetIntegerValue =
        (void (*)(void *, uint32_t, int64_t))lsk_sign_fn(touch_dlsym("IOHIDEventSetIntegerValue"));
    g_tsyms.IOHIDEventSetFloatValue = lsk_sign_fn(touch_dlsym("IOHIDEventSetFloatValue"));
    g_tsyms.IOHIDEventSetSenderID =
        (void (*)(void *, uint64_t))lsk_sign_fn(touch_dlsym("IOHIDEventSetSenderID"));

    /* BackBoardServices digitizer info (020 lane 02): the real context-id
     * setter. dlopen fallback mirrors 052; on host test the mock dlsym
     * answers directly. */
    void *bks_info = touch_dlsym("BKSHIDEventSetDigitizerInfo");
    if (!bks_info) {
        touch_dlopen("/System/Library/PrivateFrameworks/BackBoardServices.framework/BackBoardServices");
        bks_info = touch_dlsym("BKSHIDEventSetDigitizerInfo");
    }
    g_tsyms.BKSHIDEventSetDigitizerInfo =
        (void (*)(void *, uint32_t, uint8_t, uint8_t, void *, double, float))
        lsk_sign_fn(bks_info);

    if (g_tsyms.sel_registerName) {
        g_tsyms.sel_respondsToSelector = g_tsyms.sel_registerName("respondsToSelector:");
        g_tsyms.sel_sharedApplication = g_tsyms.sel_registerName("sharedApplication");
        g_tsyms.sel_eventFetcher = g_tsyms.sel_registerName("_eventFetcher");
        g_tsyms.sel_receiveHIDEvent = g_tsyms.sel_registerName("_receiveHIDEvent:");
        g_tsyms.sel_keyWindow = g_tsyms.sel_registerName("keyWindow");
        g_tsyms.sel_windows = g_tsyms.sel_registerName("windows");
        g_tsyms.sel_count = g_tsyms.sel_registerName("count");
        g_tsyms.sel_objectAtIndex = g_tsyms.sel_registerName("objectAtIndex:");
        g_tsyms.sel_connectedScenes = g_tsyms.sel_registerName("connectedScenes");
        g_tsyms.sel_allObjects = g_tsyms.sel_registerName("allObjects");
        g_tsyms.sel_rootViewController = g_tsyms.sel_registerName("rootViewController");
        g_tsyms.sel_tabBarController = g_tsyms.sel_registerName("tabBarController");
        g_tsyms.sel_selectedIndex = g_tsyms.sel_registerName("selectedIndex");
        g_tsyms.sel_viewControllers = g_tsyms.sel_registerName("viewControllers");
        g_tsyms.sel_childViewControllers = g_tsyms.sel_childViewControllers ? g_tsyms.sel_childViewControllers : g_tsyms.sel_registerName("childViewControllers");
        g_tsyms.sel_allTouches = g_tsyms.sel_registerName("allTouches");
        g_tsyms.sel_sendEvent = g_tsyms.sel_registerName("sendEvent:");
        g_tsyms.sel_contextId = g_tsyms.sel_registerName("_contextId");
        g_tsyms.sel_layer = g_tsyms.sel_registerName("layer");
        g_tsyms.sel_context = g_tsyms.sel_registerName("context");
        g_tsyms.sel_layerContextId = g_tsyms.sel_registerName("contextId");
        g_tsyms.sel_window = g_tsyms.sel_registerName("window");
        g_tsyms.sel_view = g_tsyms.sel_registerName("view");
        g_tsyms.sel_hitTest = g_tsyms.sel_registerName("hitTest:withEvent:");
        g_tsyms.sel_setWindow = g_tsyms.sel_registerName("setWindow:");
        g_tsyms.sel_setView = g_tsyms.sel_registerName("setView:");
        g_tsyms.sel_phase = g_tsyms.sel_registerName("phase");
        g_tsyms.sel_setPhase = g_tsyms.sel_registerName("setPhase:");
        g_tsyms.sel_setTimestamp = g_tsyms.sel_registerName("setTimestamp:");
        g_tsyms.sel_setTapCount = g_tsyms.sel_registerName("setTapCount:");
        g_tsyms.sel_setLocationInWindow = g_tsyms.sel_registerName("_setLocationInWindow:resetPrevious:");
        g_tsyms.sel_setHidEvent = g_tsyms.sel_registerName("_setHidEvent:");
        g_tsyms.sel_setIsFirstTouchForView = g_tsyms.sel_registerName("_setIsFirstTouchForView:");
        g_tsyms.sel_setInitialTouchTimestamp = g_tsyms.sel_registerName("setInitialTouchTimestamp:");
        g_tsyms.sel_setTouchesPriv = g_tsyms.sel_registerName("_setTouches:");
        g_tsyms.sel_setTouches = g_tsyms.sel_registerName("setTouches:");
        g_tsyms.sel_setWithObject = g_tsyms.sel_registerName("setWithObject:");
        g_tsyms.sel_setWithObjectsCount = g_tsyms.sel_registerName("setWithObjects:count:");
        g_tsyms.sel_alloc = g_tsyms.sel_registerName("alloc");
        g_tsyms.sel_init = g_tsyms.sel_registerName("init");
        g_tsyms.sel_drainEvents = g_tsyms.sel_registerName("drainEventsIntoEnvironment:");
        g_tsyms.sel_dispatcherReceived = g_tsyms.sel_registerName("eventFetcherDidReceiveEvents:");
        g_tsyms.sel_setEventTimestamp = g_tsyms.sel_registerName("_setTimestamp:");
        g_tsyms.sel_touchesEvent = g_tsyms.sel_registerName("_touchesEvent");
        g_tsyms.sel_touchesEventForWindow = g_tsyms.sel_registerName("_touchesEventForWindow:");
        g_tsyms.sel_screen = g_tsyms.sel_registerName("screen");
        g_tsyms.sel_clearTouches = g_tsyms.sel_registerName("_clearTouches");
        g_tsyms.sel_addTouch = g_tsyms.sel_registerName("_addTouch:forDelayedDelivery:");
        g_tsyms.sel_removeTouch = g_tsyms.sel_registerName("_removeTouch:");
        g_tsyms.sel_containsObject = g_tsyms.sel_registerName("containsObject:");
        g_tsyms.sel_setEventHID = g_tsyms.sel_registerName("_setHIDEvent:");
    }
    if (g_touch_trace) {
        if (g_tsyms.sel_registerName) g_tsyms.sel_tapCount = g_tsyms.sel_registerName("tapCount");
        g_tsyms.object_getClassName = lsk_sign_fn(touch_dlsym("object_getClassName"));
        g_tsyms.sel_getName = lsk_sign_fn(touch_dlsym("sel_getName"));
        if (g_tsyms.objc_getClass && g_tsyms.sel_registerName) {
            g_tsyms.switch_class = g_tsyms.objc_getClass("UISwitch");
            g_tsyms.sel_isKind = g_tsyms.sel_registerName("isKindOfClass:");
            g_tsyms.sel_isOn = g_tsyms.sel_registerName("isOn");
        }
    }

    return (g_tsyms.objc_getClass && g_tsyms.sel_registerName && g_tsyms.objc_msgSend &&
            g_tsyms.IOHIDEventCreateDigitizerEvent &&
            g_tsyms.IOHIDEventCreateDigitizerFingerEvent &&
            g_tsyms.IOHIDEventAppendEvent && g_tsyms.CFRelease) ? 0 : -1;
}

static inline uint8_t objc_responds(void *obj, void *sel) {
    if (!obj || !sel || !g_tsyms.objc_msgSend || !g_tsyms.sel_respondsToSelector) {
        return 0;
    }
    uint8_t (*fn)(void *, void *, void *) =
        (uint8_t (*)(void *, void *, void *))g_tsyms.objc_msgSend;
    return fn(obj, g_tsyms.sel_respondsToSelector, sel) ? 1 : 0;
}

/* ------------------------------------------------------------------ */
/* Sender ID, timestamps, queue probes                                */
/* ------------------------------------------------------------------ */

#ifndef TOUCH_HOST_TEST
struct touch_mach_timebase_info {
    uint32_t numer;
    uint32_t denom;
};
extern int touch_lsk_mach_timebase_info(struct touch_mach_timebase_info *info)
    __asm__("_mach_timebase_info");
#endif

/* Parse an IOSWINE_TOUCH_SENDER_ID value: "magic" for the legacy
 * constant, "0" for undefined, "0x..." hex, or decimal. Returns 0 on
 * success, -1 on anything else. No libc. */
static int touch_parse_u64(const char *s, uint64_t *out) {
    uint64_t v = 0;
    int base = 10;
    size_t i = 0;
    if (!s || !out || !s[0]) return -1;
    if (s[0] == 'm') {
        if (s[1] == 'a' && s[2] == 'g' && s[3] == 'i' && s[4] == 'c' && s[5] == '\0') {
            *out = TOUCH_SENDER_ID_MAGIC;
            return 0;
        }
        return -1;
    }
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        base = 16;
        i = 2;
        if (!s[2]) return -1;
    }
    for (; s[i]; i++) {
        uint64_t d;
        char c = s[i];
        if (c >= '0' && c <= '9') d = (uint64_t)(c - '0');
        else if (base == 16 && c >= 'a' && c <= 'f') d = (uint64_t)(c - 'a' + 10);
        else if (base == 16 && c >= 'A' && c <= 'F') d = (uint64_t)(c - 'A' + 10);
        else return -1;
        if (d >= (uint64_t)base) return -1;
        if (v > (UINT64_MAX - d) / (uint64_t)base) return -1;
        v = v * (uint64_t)base + d;
    }
    *out = v;
    return 0;
}

/* Fall back to 1 tick = 1 ns if the timebase is unavailable. */
static double touch_ns_per_tick(void) {
    uint32_t numer = 1;
    uint32_t denom = 1;
#ifdef TOUCH_HOST_TEST
    if (g_test_ops && g_test_ops->timebase_fn) {
        uint32_t n = 0;
        uint32_t d = 0;
        if (g_test_ops->timebase_fn(&n, &d) == 0 && n != 0 && d != 0) {
            numer = n;
            denom = d;
        }
    }
#else
    {
        struct touch_mach_timebase_info tb;
        tb.numer = 0;
        tb.denom = 0;
        if (touch_lsk_mach_timebase_info(&tb) == 0 && tb.denom != 0 && tb.numer != 0) {
            numer = tb.numer;
            denom = tb.denom;
        }
    }
#endif
    return (double)numer / (double)denom;
}

static double touch_timestamp_seconds(uint64_t ticks) {
    return (double)ticks * touch_ns_per_tick() / 1e9;
}

static int64_t touch_present_now_ns(void);

/* Stamp in the guest's monotonic domain using the down-to-sample interval
 * on the wire, excluding the wall time spent waiting for snapshot work. */
static uint64_t touch_sample_ticks(const touch_slot_t *s) {
    uint64_t now = touch_mach_abs_time();
    uint64_t stamp = now;
    if (s->action == ISWS_TOUCH_DOWN) {
        unsigned i = 0;
        while (i < ISWS_MAX_POINTERS && !g_fingers[i].active) ++i;
        if (i == ISWS_MAX_POINTERS) {
            g_event_clock.wire_ns = s->timestamp_ns;
            g_event_clock.ticks = now;
            /* Anchor a queued DOWN at sample time. Otherwise immediately
             * replayed motion gets identical timestamps (zero velocity). */
            int64_t clock_ns = touch_present_now_ns();
            if (g_reader_start_ns > 0 && s->timestamp_ns >= g_reader_start_ns && clock_ns > s->timestamp_ns) {
                double age = (double)(clock_ns - s->timestamp_ns) / touch_ns_per_tick();
                if (age < (double)now) g_event_clock.ticks -= (uint64_t)age;
            }
        }
    }
    if (g_event_clock.wire_ns > 0 && s->timestamp_ns >= g_event_clock.wire_ns && now >= g_event_clock.ticks) {
        double delta = (double)(s->timestamp_ns - g_event_clock.wire_ns) / touch_ns_per_tick();
        if (delta < (double)(now - g_event_clock.ticks)) stamp = g_event_clock.ticks + (uint64_t)delta;
    }
    /* Never send a future stamp or go backwards on bad wire timestamps. */
    if (stamp < g_event_clock.last_ticks) stamp = g_event_clock.last_ticks;
    g_event_clock.last_ticks = stamp;
    return stamp;
}

/* Sender ID for the HID event. The legacy magic constant is a
 * per-device IORegistry entry ID from another device; it cannot be this
 * device's digitizer ID, so it is only used when the env override says
 * "magic". Default is the key window's _contextId, the only real
 * in-process routing value; 0 means undefined.
 * Returns the chosen value; logs it in trace mode. */
static uint64_t touch_choose_sender_id(uint32_t ctx_id) {
    uint64_t id;
    if (g_sender_override) {
        id = g_sender_override_value;
    } else if (ctx_id != 0) {
        id = (uint64_t)ctx_id;
    } else {
        id = 0;
    }
    if (g_touch_trace) {
        char buf[96];
        size_t pos = 0;
        const char *p = "[touch] sender id ";
        for (size_t i = 0; p[i]; i++) buf[pos++] = p[i];
        pos += fmt_u64(buf + pos, id);
        const char *q = " ctx=";
        for (size_t i = 0; q[i]; i++) buf[pos++] = q[i];
        pos += fmt_u64(buf + pos, (uint64_t)ctx_id);
        buf[pos++] = '\n';
        touch_log_write(buf, pos);
    }
    return id;
}

/* Resolve the context id stamped on the HID event (020 lane 02).
 *
 * Device evidence (019 round 1): -[UIWindow _contextId] returned
 * 2660229795 (0x9e8fe2a3) in the selftest run and 3695415077
 * (0xdc438f25) in the interactive run. A real CAContext contextId is a
 * small render-server-assigned integer, stable across runs for the same
 * window; these values are large, high-bit-set, and differ per run, so
 * _contextId is returning garbage here (uninitialized memory or a
 * pointer fragment, not a routing id). 019 stamped that garbage as the
 * event's context id, and 052 (which DID reach sendEvent: with touch
 * count 1) still never reached -[UIWindow sendEvent:]: the touch had
 * no window, because the dispatcher resolves the window from the
 * event's context id against the window's layer CAContext [guess on
 * the exact lookup; the drop stage itself is device-observed].
 *
 * Candidates, in priority order:
 *   1. IOSWINE_TOUCH_CTX_ID env override (decimal or 0x-hex).
 *   2. [[win layer] context].contextId: CALayer.context and
 *      CAContext.contextId are public API, and the layer's context is
 *      the authoritative owner of the id.
 *   3. [win _contextId] (the 019 source; kept as fallback only).
 *   4. 0 (no context id; the event is stamped with none, as 019 did).
 * The two _contextId reads are compared in trace mode: if they differ,
 * _contextId is non-deterministic on this device and must not be
 * trusted. The resolution is trace-logged the first time and whenever
 * the chosen value changes. */
static uint32_t touch_resolve_context_id(void *win) {
    uint32_t win_ctx = 0;
    uint32_t win_ctx2 = 0;
    uint32_t layer_ctx = 0;
    uint32_t use = 0;
    if (win) {
        if (g_tsyms.sel_contextId && objc_responds(win, g_tsyms.sel_contextId)) {
            win_ctx = (uint32_t)(uintptr_t)((void *(*)(void *, void *))g_tsyms.objc_msgSend)(
                win, g_tsyms.sel_contextId);
            win_ctx2 = win_ctx;
            if (g_touch_trace) {
                win_ctx2 = (uint32_t)(uintptr_t)((void *(*)(void *, void *))g_tsyms.objc_msgSend)(
                    win, g_tsyms.sel_contextId);
            }
        }
        if (g_tsyms.sel_layer && objc_responds(win, g_tsyms.sel_layer)) {
            void *layer = ((void *(*)(void *, void *))g_tsyms.objc_msgSend)(
                win, g_tsyms.sel_layer);
            if (layer && g_tsyms.sel_context && objc_responds(layer, g_tsyms.sel_context)) {
                void *cactx = ((void *(*)(void *, void *))g_tsyms.objc_msgSend)(
                    layer, g_tsyms.sel_context);
                if (cactx && g_tsyms.sel_layerContextId &&
                    objc_responds(cactx, g_tsyms.sel_layerContextId)) {
                    layer_ctx = (uint32_t)(uintptr_t)((void *(*)(void *, void *))g_tsyms.objc_msgSend)(
                        cactx, g_tsyms.sel_layerContextId);
                }
            }
        }
    }
    if (g_ctx_override) {
        use = (uint32_t)g_ctx_override_value;
    } else if (layer_ctx != 0) {
        use = layer_ctx;
    } else {
        use = win_ctx;
    }
    if (g_touch_trace && (!g_ctx_logged || use != g_ctx_last_logged)) {
        char buf[128];
        size_t pos = 0;
        const char *p = "[touch] ctx win=";
        for (size_t i = 0; p[i]; i++) buf[pos++] = p[i];
        pos += fmt_u64(buf + pos, (uint64_t)win_ctx);
        p = " win2=";
        for (size_t i = 0; p[i]; i++) buf[pos++] = p[i];
        pos += fmt_u64(buf + pos, (uint64_t)win_ctx2);
        p = " layer=";
        for (size_t i = 0; p[i]; i++) buf[pos++] = p[i];
        pos += fmt_u64(buf + pos, (uint64_t)layer_ctx);
        p = " use=";
        for (size_t i = 0; p[i]; i++) buf[pos++] = p[i];
        pos += fmt_u64(buf + pos, (uint64_t)use);
        buf[pos++] = '\n';
        touch_log_write(buf, pos);
        g_ctx_logged = 1;
        g_ctx_last_logged = use;
    }
    return use;
}

/* Count of an NSArray-like ivar on an object, or -1 when the ivar is
 * absent, nil, or does not respond to -count. */
static void *touch_ivar(void *obj, const char *name);

static long touch_ivar_count(void *obj, const char *name) {
    void *arr;
    if (!obj || !name) return -1;
    arr = touch_ivar(obj, name);
    if (!arr) return -1;
    if (!g_tsyms.sel_count || !objc_responds(arr, g_tsyms.sel_count)) return -1;
    return (long)(uintptr_t)((void *(*)(void *, void *))g_tsyms.objc_msgSend)(
        arr, g_tsyms.sel_count);
}

/* Trace probe: how many HID events are sitting in the fetcher queues.
 * After _receiveHIDEventInternal: returns, filtered must have grown by
 * one per event; if it stays 0, Internal dropped the event. Logged only
 * in trace mode. */
static void touch_log_queue_counts(void *fetcher) {
    long filtered;
    long raw;
    char buf[80];
    size_t pos = 0;
    const char *p;
    if (!g_touch_trace || !fetcher) return;
    filtered = touch_ivar_count(fetcher, "_incomingHIDEventsFiltered");
    raw = touch_ivar_count(fetcher, "_incomingHIDEvents");
    p = "[touch] queue filtered=";
    for (size_t i = 0; p[i]; i++) buf[pos++] = p[i];
    if (filtered < 0) {
        buf[pos++] = '-';
    } else {
        pos += fmt_u64(buf + pos, (uint64_t)filtered);
    }
    p = " raw=";
    for (size_t i = 0; p[i]; i++) buf[pos++] = p[i];
    if (raw < 0) {
        buf[pos++] = '-';
    } else {
        pos += fmt_u64(buf + pos, (uint64_t)raw);
    }
    buf[pos++] = '\n';
    touch_log_write(buf, pos);
}

/* ------------------------------------------------------------------ */
/* Diagnostic sendEvent: tracing                                      */
/* ------------------------------------------------------------------ */

static void sendEvent_hook(void *self, void *cmd, void *event) {
    /* Count every delivery, whether or not tracing is on. This is the
     * end-to-end signal the selftest reports (F11). */
    g_sendevent_count++;
#if defined(__aarch64__) && !defined(TOUCH_HOST_TEST)
    if (sys0(SYS_gettid) != sys0(SYS_getpid))
        touch_log_str("[touch] SENDEVENT OFF MAIN THREAD\n");
#endif
    if (g_touch_trace) {
        uint64_t count = 0;
        if (event && g_tsyms.sel_allTouches && objc_responds(event, g_tsyms.sel_allTouches)) {
            void *touches = ((void *(*)(void *, void *))g_tsyms.objc_msgSend)(event, g_tsyms.sel_allTouches);
            if (touches && g_tsyms.sel_count && objc_responds(touches, g_tsyms.sel_count)) {
                count = (uint64_t)(uintptr_t)((void *(*)(void *, void *))g_tsyms.objc_msgSend)(touches, g_tsyms.sel_count);
            }
        }
        /* Log every call, including count 0: a sendEvent: with an empty
         * event means hit-testing found no view, which is itself the
         * diagnosis. The old code only logged count > 0 and hid that. */
        {
            char buf[64];
            size_t pos = 0;
            const char *p = "[touch] sendEvent: reached with touch count ";
            for (size_t i = 0; p[i]; i++) buf[pos++] = p[i];
            pos += fmt_u64(buf + pos, count);
            buf[pos++] = '\n';
            touch_log_write(buf, pos);
        }
    }
    if (g_sendEvent_orig) {
        g_sendEvent_orig(self, cmd, event);
    }
}

/* Trace hook for -[UIEventFetcher drainEventsIntoEnvironment:]. Logs the
 * drain and the queue count at drain time, then chains to the original. */
static void drain_hook(void *self, void *cmd, void *env) {
    if (g_touch_trace) {
        touch_log_str("[touch] drain events\n");
        touch_log_queue_counts(self);
    }
    if (g_drain_orig) {
        g_drain_orig(self, cmd, env);
    }
}

/* Trace hook for -[UIEventDispatcher eventFetcherDidReceiveEvents:].
 * Its firing proves _receiveHIDEventInternal: signalled the dispatcher. */
static void dispatcher_received_hook(void *self, void *cmd, void *arg) {
    if (g_touch_trace) {
        touch_log_str("[touch] dispatcher received events\n");
    }
    if (g_dispatcher_received_orig) {
        g_dispatcher_received_orig(self, cmd, arg);
    }
}

static void touch_down_handoff(uint32_t id);
static void touch_delayed_action(void *action, void *cmd, double delay);
static void (*g_delayed_action_orig)(void *, void *, double);
/* Only on main, for the duration of the injected Began's sendEvent:. */
static void *g_down_event;
static void *g_window_down_event;
static uint32_t g_down_id;

/* UIKit enters its gesture environment in the base window implementation.
 * Cold UIApplication dispatch and an app's window override can do substantial
 * work before this point (e.g. ControlProbe prints before calling super). */
static void window_sendEvent_hook(void *self, void *cmd, void *event) {
    if (g_touch_trace) {
        touch_log_str("[touch] window sendEvent:\n");
    }
    if (g_window_sendEvent_orig) {
        if (event && event == g_down_event) {
            g_down_event = NULL;
            touch_down_handoff(g_down_id);
            g_window_down_event = event;
            g_window_sendEvent_orig(self, cmd, event);
            g_window_down_event = NULL;
            return;
        }
        g_window_sendEvent_orig(self, cmd, event);
    }
}

static void install_sendevent_hook(void *app) {
    /* Installed on the first injected event in every mode, not only
     * trace/selftest. The sendEvent: count is the delivery signal the
     * combined route's fallback reads (no delivery observed for this
     * phase means the HID chain dropped it), so the hook must be in
     * place for ordinary taps too, not just for traced or selftest
     * runs. The hook itself is one atomic increment plus a chain to
     * the original; it logs only in trace mode. */
    if (g_sendevent_hooked || !app) return;
    g_sendevent_hooked = 1;
    if (!g_tsyms.class_getInstanceMethod || !g_tsyms.method_setImplementation ||
        !g_tsyms.object_getClass || !g_tsyms.sel_sendEvent) return;
    void *cls = g_tsyms.object_getClass(app);
    void *m = g_tsyms.class_getInstanceMethod(cls, g_tsyms.sel_sendEvent);
    if (!m) {
        void *app_cls = g_tsyms.objc_getClass("UIApplication");
        if (app_cls) m = g_tsyms.class_getInstanceMethod(app_cls, g_tsyms.sel_sendEvent);
    }
    if (m) {
        void *orig = g_tsyms.method_setImplementation(m, (void *)lsk_sign_fn(sendEvent_hook));
        g_sendEvent_orig = (send_event_fn)lsk_sign_fn(orig);
    }
}

static uint8_t touch_trace_app_action(void *, void *, void *, void *, void *, void *);
static void touch_trace_press_elapsed(void *press, void *cmd, void *info);

/* Install the window handoff and optional trace hooks once. */
static void install_pipeline_hooks(void *app, void *fetcher, void *disp) {
    void *m;
    void *orig;
    if (g_pipeline_hooks_installed) return;
    g_pipeline_hooks_installed = 1;
    if (!g_tsyms.class_getInstanceMethod || !g_tsyms.method_setImplementation ||
        !g_tsyms.object_getClass) return;
    if (g_tsyms.sel_sendEvent) {
        void *win_cls = g_tsyms.objc_getClass("UIWindow");
        m = win_cls ? g_tsyms.class_getInstanceMethod(win_cls, g_tsyms.sel_sendEvent) : NULL;
        if (m) {
            orig = g_tsyms.method_setImplementation(m, lsk_sign_fn(window_sendEvent_hook));
            g_window_sendEvent_orig = (send_event_fn)lsk_sign_fn(orig);
        }
    }
    if (g_delivery.loop && g_tsyms.CFDateGetAbsoluteTime && g_tsyms.sel_registerName) {
        void *cls = g_tsyms.objc_getClass("UIDelayedAction");
        void *sel = g_tsyms.sel_registerName("touchWithDelay:");
        m = cls ? g_tsyms.class_getInstanceMethod(cls, sel) : NULL;
        if (m) {
            orig = g_tsyms.method_setImplementation(m, lsk_sign_fn(touch_delayed_action));
            g_delayed_action_orig = lsk_sign_fn(orig);
        }
    }
    if (!g_touch_trace) return;
    if (g_tsyms.switch_class && g_tsyms.object_getClassName && g_tsyms.sel_getName) {
        void *app_cls = g_tsyms.object_getClass(app);
        void *action = g_tsyms.sel_registerName("sendAction:to:from:forEvent:");
        m = app_cls ? g_tsyms.class_getInstanceMethod(app_cls, action) : NULL;
        if (m) {
            orig = g_tsyms.method_setImplementation(m, lsk_sign_fn(touch_trace_app_action));
            g_app_action_orig = lsk_sign_fn(orig);
        }
    }
    touch_log_str(g_app_action_orig ? "[touch] switch action hook=1\n" : "[touch] switch action hook=0\n");
    void *press_cls = g_tsyms.objc_getClass("UILongPressGestureRecognizer");
    if (press_cls && g_tsyms.objc_loadWeak && g_tsyms.objc_storeWeak) {
        m = g_tsyms.class_getInstanceMethod(press_cls, g_tsyms.sel_registerName("enoughTimeElapsed:"));
        if (m) {
            orig = g_tsyms.method_setImplementation(m, lsk_sign_fn(touch_trace_press_elapsed));
            g_press_elapsed_orig = lsk_sign_fn(orig);
        }
    }
    touch_log_str(g_press_elapsed_orig ? "[touch] press elapsed hook=1\n" : "[touch] press elapsed hook=0\n");
    if (!g_tsyms.objc_storeWeak || !g_tsyms.objc_loadWeak)
        touch_log_str("[touch] switch weak sampling unavailable\n");
    if (fetcher && g_tsyms.sel_drainEvents) {
        m = g_tsyms.class_getInstanceMethod(g_tsyms.object_getClass(fetcher),
                                            g_tsyms.sel_drainEvents);
        if (m) {
            orig = g_tsyms.method_setImplementation(m, (void *)lsk_sign_fn(drain_hook));
            g_drain_orig = (drain_fn)lsk_sign_fn(orig);
        }
    }
    if (disp && g_tsyms.sel_dispatcherReceived) {
        m = g_tsyms.class_getInstanceMethod(g_tsyms.object_getClass(disp),
                                            g_tsyms.sel_dispatcherReceived);
        if (m) {
            orig = g_tsyms.method_setImplementation(m, (void *)lsk_sign_fn(dispatcher_received_hook));
            g_dispatcher_received_orig = (dispatcher_received_fn)lsk_sign_fn(orig);
        }
    } else if (g_tsyms.sel_dispatcherReceived) {
        void *disp_cls = g_tsyms.objc_getClass ? g_tsyms.objc_getClass("UIEventDispatcher") : NULL;
        if (disp_cls) {
            m = g_tsyms.class_getInstanceMethod(disp_cls, g_tsyms.sel_dispatcherReceived);
            if (m) {
                orig = g_tsyms.method_setImplementation(m, (void *)lsk_sign_fn(dispatcher_received_hook));
                g_dispatcher_received_orig = (dispatcher_received_fn)lsk_sign_fn(orig);
            }
        }
    }
}

/* ------------------------------------------------------------------ */
/* Coordinate mapping and window size                                 */
/* ------------------------------------------------------------------ */

void touch_set_window_size(double width_pts, double height_pts) {
    if (!is_finite_f64(width_pts) || !is_finite_f64(height_pts)) return;
    if (width_pts <= 0.0 || height_pts <= 0.0) return;
    if (width_pts > 16384.0 || height_pts > 16384.0) return;
    touch_lock(&g_win_lock);
    g_win_w = width_pts;
    g_win_h = height_pts;
    g_win_size_set = 1;
    touch_unlock(&g_win_lock);
}

static void get_window_size(double *w_out, double *h_out) {
    touch_lock(&g_win_lock);
    if (g_win_size_set) {
        *w_out = g_win_w;
        *h_out = g_win_h;
    } else {
        *w_out = TOUCH_DEFAULT_WIN_W;
        *h_out = TOUCH_DEFAULT_WIN_H;
    }
    touch_unlock(&g_win_lock);
}

int touch_map_coords(const isws_touch_t *t, uint32_t client_w, uint32_t client_h,
                     double win_w, double win_h,
                     double *norm_x_out, double *norm_y_out,
                     double *win_x_out, double *win_y_out) {
    double nx;
    double ny;
    if (!t || client_w == 0 || client_h == 0) return -1;
    if (!is_finite_f32(t->x) || !is_finite_f32(t->y)) return -1;
    if (!is_finite_f64(win_w) || !is_finite_f64(win_h) || win_w <= 0.0 || win_h <= 0.0) {
        return -1;
    }
    nx = (double)t->x / (double)client_w;
    ny = (double)t->y / (double)client_h;
    if (nx < 0.0) nx = 0.0;
    if (nx > 1.0) nx = 1.0;
    if (ny < 0.0) ny = 0.0;
    if (ny > 1.0) ny = 1.0;
    if (norm_x_out) *norm_x_out = nx;
    if (norm_y_out) *norm_y_out = ny;
    if (win_x_out) *win_x_out = nx * win_w;
    if (win_y_out) *win_y_out = ny * win_h;
    return 0;
}

/* ------------------------------------------------------------------ */
/* IOHIDEvent construction & injection (main run loop)                */
/* ------------------------------------------------------------------ */

static void *touch_ivar(void *obj, const char *name) {
    void *iv;
    if (!obj || !name) return NULL;
    if (!g_tsyms.object_getClass || !g_tsyms.class_getInstanceVariable || !g_tsyms.ivar_getOffset) {
        return NULL;
    }
    iv = g_tsyms.class_getInstanceVariable(g_tsyms.object_getClass(obj), name);
    if (!iv) return NULL;
    return *(void **)((char *)obj + g_tsyms.ivar_getOffset(iv));
}

static void *touch_find_fetcher(void *app) {
    void *f;
    if (!app) return NULL;
    if (objc_responds(app, g_tsyms.sel_eventFetcher)) {
        f = ((void *(*)(void *, void *))g_tsyms.objc_msgSend)(app, g_tsyms.sel_eventFetcher);
        if (f) return f;
    }
    f = touch_ivar(app, "_eventFetcher");
    if (f) return f;
    return touch_ivar(touch_ivar(app, "_eventDispatcher"), "_eventFetcher");
}

static void *touch_find_window(void *app) {
    if (!app) return NULL;
    /* 1. Try [app keyWindow] */
    if (g_tsyms.sel_keyWindow && objc_responds(app, g_tsyms.sel_keyWindow)) {
        void *w = ((void *(*)(void *, void *))g_tsyms.objc_msgSend)(app, g_tsyms.sel_keyWindow);
        if (w) return w;
    }
    void *kw = touch_ivar(app, "_keyWindow");
    if (kw) return kw;
    /* 2. Try [app windows] */
    if (g_tsyms.sel_windows && objc_responds(app, g_tsyms.sel_windows)) {
        void *wins = ((void *(*)(void *, void *))g_tsyms.objc_msgSend)(app, g_tsyms.sel_windows);
        if (wins && g_tsyms.sel_count && objc_responds(wins, g_tsyms.sel_count)) {
            uint64_t cnt = (uint64_t)(uintptr_t)((void *(*)(void *, void *))g_tsyms.objc_msgSend)(wins, g_tsyms.sel_count);
            if (cnt > 0 && g_tsyms.sel_objectAtIndex) {
                void *w = ((void *(*)(void *, void *, uint64_t))g_tsyms.objc_msgSend)(wins, g_tsyms.sel_objectAtIndex, 0);
                if (w) return w;
            }
        }
    }
    /* 3. Try [app connectedScenes] */
    if (g_tsyms.sel_connectedScenes && objc_responds(app, g_tsyms.sel_connectedScenes)) {
        void *scenes = ((void *(*)(void *, void *))g_tsyms.objc_msgSend)(app, g_tsyms.sel_connectedScenes);
        if (scenes && g_tsyms.sel_allObjects && objc_responds(scenes, g_tsyms.sel_allObjects)) {
            void *arr = ((void *(*)(void *, void *))g_tsyms.objc_msgSend)(scenes, g_tsyms.sel_allObjects);
            if (arr && g_tsyms.sel_count && objc_responds(arr, g_tsyms.sel_count)) {
                uint64_t scnt = (uint64_t)(uintptr_t)((void *(*)(void *, void *))g_tsyms.objc_msgSend)(arr, g_tsyms.sel_count);
                for (uint64_t i = 0; i < scnt; i++) {
                    void *scene = ((void *(*)(void *, void *, uint64_t))g_tsyms.objc_msgSend)(arr, g_tsyms.sel_objectAtIndex, i);
                    if (scene && g_tsyms.sel_windows && objc_responds(scene, g_tsyms.sel_windows)) {
                        void *sw = ((void *(*)(void *, void *))g_tsyms.objc_msgSend)(scene, g_tsyms.sel_windows);
                        if (sw && g_tsyms.sel_count && objc_responds(sw, g_tsyms.sel_count)) {
                            uint64_t wcnt = (uint64_t)(uintptr_t)((void *(*)(void *, void *))g_tsyms.objc_msgSend)(sw, g_tsyms.sel_count);
                            if (wcnt > 0 && g_tsyms.sel_objectAtIndex) {
                                void *w = ((void *(*)(void *, void *, uint64_t))g_tsyms.objc_msgSend)(sw, g_tsyms.sel_objectAtIndex, 0);
                                if (w) return w;
                            }
                        }
                    }
                }
            }
        }
    }
    return NULL;
}

static void *touch_find_tab_bar_controller(void *app) {
    void *win = touch_find_window(app);
    if (!win) return NULL;
    void *root_vc = NULL;
    if (g_tsyms.sel_rootViewController && objc_responds(win, g_tsyms.sel_rootViewController)) {
        root_vc = ((void *(*)(void *, void *))g_tsyms.objc_msgSend)(win, g_tsyms.sel_rootViewController);
    }
    if (!root_vc) return NULL;

    if (g_tsyms.sel_selectedIndex && objc_responds(root_vc, g_tsyms.sel_selectedIndex)) {
        return root_vc;
    }
    if (g_tsyms.sel_tabBarController && objc_responds(root_vc, g_tsyms.sel_tabBarController)) {
        void *tbc = ((void *(*)(void *, void *))g_tsyms.objc_msgSend)(root_vc, g_tsyms.sel_tabBarController);
        if (tbc && g_tsyms.sel_selectedIndex && objc_responds(tbc, g_tsyms.sel_selectedIndex)) {
            return tbc;
        }
    }
    if (g_tsyms.sel_childViewControllers && objc_responds(root_vc, g_tsyms.sel_childViewControllers)) {
        void *cvcs = ((void *(*)(void *, void *))g_tsyms.objc_msgSend)(root_vc, g_tsyms.sel_childViewControllers);
        if (cvcs && g_tsyms.sel_count && objc_responds(cvcs, g_tsyms.sel_count)) {
            uint64_t cnt = (uint64_t)(uintptr_t)((void *(*)(void *, void *))g_tsyms.objc_msgSend)(cvcs, g_tsyms.sel_count);
            for (uint64_t i = 0; i < cnt; i++) {
                void *c = ((void *(*)(void *, void *, uint64_t))g_tsyms.objc_msgSend)(cvcs, g_tsyms.sel_objectAtIndex, i);
                if (c && g_tsyms.sel_selectedIndex && objc_responds(c, g_tsyms.sel_selectedIndex)) {
                    return c;
                }
            }
        }
    }
    if (g_tsyms.sel_viewControllers && objc_responds(root_vc, g_tsyms.sel_viewControllers)) {
        void *vcs = ((void *(*)(void *, void *))g_tsyms.objc_msgSend)(root_vc, g_tsyms.sel_viewControllers);
        if (vcs && g_tsyms.sel_count && objc_responds(vcs, g_tsyms.sel_count)) {
            uint64_t cnt = (uint64_t)(uintptr_t)((void *(*)(void *, void *))g_tsyms.objc_msgSend)(vcs, g_tsyms.sel_count);
            for (uint64_t i = 0; i < cnt; i++) {
                void *c = ((void *(*)(void *, void *, uint64_t))g_tsyms.objc_msgSend)(vcs, g_tsyms.sel_objectAtIndex, i);
                if (c && g_tsyms.sel_selectedIndex && objc_responds(c, g_tsyms.sel_selectedIndex)) {
                    return c;
                }
            }
        }
    }
    return NULL;
}

static uint64_t touch_get_tab_index(void) {
    void *pool = NULL;
    if (ensure_inject_syms() != 0) return 0;
    if (g_tsyms.objc_autoreleasePoolPush) {
        pool = g_tsyms.objc_autoreleasePoolPush();
    }
    void *app_cls = g_tsyms.objc_getClass("UIApplication");
    if (!app_cls || !g_tsyms.sel_sharedApplication || !objc_responds(app_cls, g_tsyms.sel_sharedApplication)) {
        if (pool && g_tsyms.objc_autoreleasePoolPop) g_tsyms.objc_autoreleasePoolPop(pool);
        return 0;
    }
    void *app = ((void *(*)(void *, void *))g_tsyms.objc_msgSend)(app_cls, g_tsyms.sel_sharedApplication);
    if (!app) {
        if (pool && g_tsyms.objc_autoreleasePoolPop) g_tsyms.objc_autoreleasePoolPop(pool);
        return 0;
    }
    void *tbc = touch_find_tab_bar_controller(app);
    if (!tbc || !g_tsyms.sel_selectedIndex || !objc_responds(tbc, g_tsyms.sel_selectedIndex)) {
        if (pool && g_tsyms.objc_autoreleasePoolPop) g_tsyms.objc_autoreleasePoolPop(pool);
        return 0;
    }
    uint64_t idx = (uint64_t)(uintptr_t)((void *(*)(void *, void *))g_tsyms.objc_msgSend)(tbc, g_tsyms.sel_selectedIndex);
    if (pool && g_tsyms.objc_autoreleasePoolPop) g_tsyms.objc_autoreleasePoolPop(pool);
    return idx;
}

/* A 2D point passed by value through objc_msgSend (CGPoint layout:
 * two doubles). */
typedef struct {
    double x;
    double y;
} touch_point_t;

/* One uninterrupted, single-finger series on the main queue. The presenter
 * recycles pointer slots, and UIKit can recycle view addresses between taps. */
static struct {
    unsigned long count;
    int ended;
    uint32_t id;
    int64_t began_ns, last_ns;
    touch_point_t origin;
    void *weak_window, *weak_view;
} g_tap;

static void *touch_get_object(void *obj, void *selector);
static size_t touch_trace_text(char *out, const char *text);

static void touch_tap_reset(const char *reason) {
    if (!g_tap.count) return;
    if (g_touch_trace && reason) {
        char buf[96];
        size_t n = touch_trace_text(buf, "[touch] tap reset=");
        n += touch_trace_text(buf + n, reason);
        buf[n++] = '\n';
        touch_log_write(buf, n);
    }
    g_tsyms.objc_storeWeak(&g_tap.weak_window, NULL);
    g_tsyms.objc_storeWeak(&g_tap.weak_view, NULL);
    g_tap.count = 0;
}

/* Observe even same-position MOVEs that won't need a UIKit delivery. Only
 * compare source timestamps: a stalled main queue may drain seconds of
 * input in one turn. Zero is the protocol's unknown timestamp. */
static void touch_tap_observe(const touch_slot_t *s) {
    int64_t ns = s->timestamp_ns;
    if (s->action == ISWS_TOUCH_DOWN) {
        /* A stale DOWN cannot seed another tap. Check the live slots too:
         * a second contact can arrive with a stale wire count. */
        if (g_tap.count && ns <= g_tap.last_ns) ns = 0;
        if (s->pointer_count != 1) ns = 0;
        for (uint32_t i = 0; i < ISWS_MAX_POINTERS; i++) {
            if (i != s->pointer_id && g_fingers[i].active) ns = 0;
        }
        if (g_tap.count && (!g_tap.ended || s->pointer_id != g_tap.id || ns <= 0 ||
                            ns - g_tap.last_ns > TOUCH_TAP_GAP_NS)) touch_tap_reset("down sequence/time");
        g_tap.began_ns = ns;
    } else if (g_tap.count && (g_tap.ended || s->pointer_id != g_tap.id || s->pointer_count != 1 ||
                               s->action == ISWS_TOUCH_CANCEL || ns < g_tap.last_ns ||
                               ns - g_tap.began_ns > TOUCH_TAP_HOLD_NS)) {
        touch_tap_reset("contact sequence/time");
    }
    g_tap.last_ns = ns;
}

static unsigned long touch_tap_count(uint32_t action, uint32_t id, touch_point_t pt, void *window, void *view) {
    if (g_tap.count) {
        double dx = pt.x - g_tap.origin.x, dy = pt.y - g_tap.origin.y;
        void *hit = g_tsyms.objc_loadWeak(&g_tap.weak_view);
        double slop = action == ISWS_TOUCH_DOWN ? TOUCH_MULTITAP_SLOP_PT : TOUCH_TAP_SLOP_PT;
        if (dx * dx + dy * dy > slop * slop) {
            touch_tap_reset("distance");
        } else if (!window || g_tsyms.objc_loadWeak(&g_tap.weak_window) != window) {
            touch_tap_reset("window");
        } else if (!hit) {
            touch_tap_reset("hit deallocated");
        } else if (!view && action == ISWS_TOUCH_UP) {
            /* On 23G90 a gesture can clear UITouch.view before Ended while
             * the original hit view remains in its window. Keep its weak
             * identity for the next Began; never reassign UIKit's responder. */
            if (touch_get_object(hit, g_tsyms.sel_window) != window) touch_tap_reset("hit left window");
        } else if (view != hit) {
            touch_tap_reset("hit changed");
        }
    }
    touch_finger_t *f = &g_fingers[id];
    if (action == ISWS_TOUCH_DOWN) {
        f->tap_count = 1;
        if (g_tap.began_ns > 0 && window && view && g_tsyms.objc_storeWeak && g_tsyms.objc_loadWeak) {
            g_tsyms.objc_storeWeak(&g_tap.weak_window, window);
            g_tsyms.objc_storeWeak(&g_tap.weak_view, view);
            g_tap.ended = 0;
            g_tap.id = id;
            g_tap.origin = pt;
            f->tap_count = ++g_tap.count;
        }
    }
    return f->tap_count;
}

/* Write a scalar value into a UITouch ivar by name (021 lane 04).
 * Fallback when the matching setter does not respond on this build:
 * the touch state (phase, location, timestamp, tap count) must still
 * reach sendEvent:, because -[UIWindow sendEvent:] re-hit-tests Began
 * touches from locationInWindow and delivers touchesBegan: by phase.
 * [guess] on the ivar names; a wrong name costs nothing (the lookup
 * returns NULL and nothing is written). Returns 1 when written. */
static int touch_set_touch_scalar_ivar(void *touch_cls, void *touch,
                                       const char *name,
                                       const void *val, size_t len) {
    void *iv;
    long off;
    size_t i;
    if (!touch_cls || !touch || !name || !val || len == 0 ||
        !g_tsyms.class_getInstanceVariable || !g_tsyms.ivar_getOffset) {
        return 0;
    }
    iv = g_tsyms.class_getInstanceVariable(touch_cls, name);
    if (!iv) return 0;
    off = g_tsyms.ivar_getOffset(iv);
    if (off < 0) return 0;
    for (i = 0; i < len; i++) {
        ((uint8_t *)touch)[(size_t)off + i] = ((const uint8_t *)val)[i];
    }
    return 1;
}

/* Trace line for one direct-path phase, shared by the KIF and the
 * fallback delivery below so both log the same format. */
static void touch_log_direct_setters(long phase, int applied, int tried) {
    char buf[64];
    size_t pos = 0;
    const char *p = "[touch] direct phase=";
    for (size_t i = 0; p[i]; i++) buf[pos++] = p[i];
    pos += fmt_u64(buf + pos, (uint64_t)phase);
    p = " setters=";
    for (size_t i = 0; p[i]; i++) buf[pos++] = p[i];
    pos += fmt_u64(buf + pos, (uint64_t)applied);
    buf[pos++] = '/';
    pos += fmt_u64(buf + pos, (uint64_t)tried);
    buf[pos++] = '\n';
    touch_log_write(buf, pos);
}

static void touch_direct_release(uint32_t id) {
    void *touch = g_direct_touches[id];
    g_direct_touches[id] = NULL;
    if (touch) {
        void *release = g_tsyms.sel_registerName("release");
        ((void (*)(void *, void *))g_tsyms.objc_msgSend)(touch, release);
    }
}

static int touch_set_target_field(void *cls, void *touch, void *setter, const char *ivar,
                                  void *value, int *tried, int *applied) {
    if (setter) {
        (*tried)++;
        if (objc_responds(touch, setter)) {
            ((void (*)(void *, void *, void *))g_tsyms.objc_msgSend)(touch, setter, value);
            (*applied)++;
            return 1;
        }
    }
    if (g_tsyms.class_getInstanceVariable && g_tsyms.object_setIvar) {
        void *iv = g_tsyms.class_getInstanceVariable(cls, ivar);
        if (iv) {
            g_tsyms.object_setIvar(touch, iv, value);
            return 1;
        }
    }
    return 0;
}

static void *touch_get_object(void *obj, void *selector) {
    if (!objc_responds(obj, selector)) return NULL;
    return ((void *(*)(void *, void *))g_tsyms.objc_msgSend)(obj, selector);
}

static size_t touch_trace_time_us(char *out, void *obj, const char *getter);

static void touch_send_direct_event(void *app, void *event, void *touch, long phase, uint32_t id) {
    if (g_touch_trace && objc_responds(touch, g_tsyms.sel_tapCount) && objc_responds(touch, g_tsyms.sel_phase)) {
        char buf[240] = "[touch] direct tapCount=";
        size_t n = touch_strlen(buf);
        unsigned long taps = ((unsigned long (*)(void *, void *))g_tsyms.objc_msgSend)(touch, g_tsyms.sel_tapCount);
        n += fmt_u64(buf + n, taps);
        const char *p = " phase=";
        for (size_t i = 0; p[i]; i++) buf[n++] = p[i];
        long guest_phase = ((long (*)(void *, void *))g_tsyms.objc_msgSend)(touch, g_tsyms.sel_phase);
        n += fmt_u64(buf + n, (uint64_t)guest_phase);
        n += touch_trace_text(buf + n, " window=");
        n += fmt_u64(buf + n, (uintptr_t)touch_get_object(touch, g_tsyms.sel_window));
        n += touch_trace_text(buf + n, " view=");
        n += fmt_u64(buf + n, (uintptr_t)touch_get_object(touch, g_tsyms.sel_view));
        n += touch_trace_text(buf + n, " beganView=");
        void *hit = g_tap.count ? g_tsyms.objc_loadWeak(&g_tap.weak_view) : NULL;
        n += fmt_u64(buf + n, (uintptr_t)hit);
        n += touch_trace_text(buf + n, " touchUs=");
        n += touch_trace_time_us(buf + n, touch, "timestamp");
        n += touch_trace_text(buf + n, " eventUs=");
        n += touch_trace_time_us(buf + n, event, "timestamp");
        buf[n++] = '\n';
        touch_log_write(buf, n);
    }
    if (phase == TOUCH_PHASE_BEGAN) {
        g_down_event = event;
        g_down_id = id;
        touch_down_handoff(id); /* fallback if the event never enters UIWindow */
    }
    ((void (*)(void *, void *, void *))g_tsyms.objc_msgSend)(app, g_tsyms.sel_sendEvent, event);
    g_down_event = NULL;
    if (!g_tap.count || phase != TOUCH_PHASE_ENDED) return;

    /* UIKit may cancel/forward synchronously, or detach a normally ended
     * touch. Check before our own shared-event cleanup detaches it. */
    void *window = touch_get_object(touch, g_tsyms.sel_window);
    void *view = touch_get_object(touch, g_tsyms.sel_view);
    if (objc_responds(touch, g_tsyms.sel_phase) &&
        ((long (*)(void *, void *))g_tsyms.objc_msgSend)(touch, g_tsyms.sel_phase) == TOUCH_PHASE_ENDED &&
        (!window || window == g_tsyms.objc_loadWeak(&g_tap.weak_window)) &&
        (!view || view == g_tsyms.objc_loadWeak(&g_tap.weak_view))) {
        g_tap.ended = 1;
    } else {
        touch_tap_reset("ended delivery");
    }
}

static void *touch_prepare_shared_event(void *app, void *window, void *hid,
                                        int preserve_active) {
    void *event;
    if (window && objc_responds(app, g_tsyms.sel_touchesEventForWindow)) {
        event = ((void *(*)(void *, void *, void *))g_tsyms.objc_msgSend)(
            app, g_tsyms.sel_touchesEventForWindow, window);
    } else {
        event = touch_get_object(app, g_tsyms.sel_touchesEvent);
    }
    if (!objc_responds(event, g_tsyms.sel_addTouch)) return NULL;
    if (!preserve_active && objc_responds(event, g_tsyms.sel_clearTouches)) {
        ((void (*)(void *, void *))g_tsyms.objc_msgSend)(event, g_tsyms.sel_clearTouches);
    }
    if (hid && objc_responds(event, g_tsyms.sel_setEventHID)) {
        ((void (*)(void *, void *, void *))g_tsyms.objc_msgSend)(event, g_tsyms.sel_setEventHID, hid);
    }
    return event;
}

static int touch_set_contains(void *set, void *touch) {
    return objc_responds(set, g_tsyms.sel_containsObject) &&
        ((uint8_t (*)(void *, void *, void *))g_tsyms.objc_msgSend)(set, g_tsyms.sel_containsObject, touch);
}

/* 23G90's digitizer dispatch completion settles live phases between samples
 * (including while a scroll-delay timer runs), and unindexes finished ones.
 * sendEvent: can synchronously cancel or remove a touch itself. */
static void touch_finish_shared_event(void *event, void *touch) {
    void *set = touch_get_object(event, g_tsyms.sel_allTouches);
    if (!touch_set_contains(set, touch) || !objc_responds(touch, g_tsyms.sel_phase)) return;
    long phase = ((long (*)(void *, void *))g_tsyms.objc_msgSend)(touch, g_tsyms.sel_phase);
    if ((phase == TOUCH_PHASE_BEGAN || phase == TOUCH_PHASE_MOVED) &&
        objc_responds(touch, g_tsyms.sel_setPhase)) {
        ((void (*)(void *, void *, long))g_tsyms.objc_msgSend)(
            touch, g_tsyms.sel_setPhase, TOUCH_PHASE_STATIONARY);
    } else if ((phase == TOUCH_PHASE_ENDED || phase == TOUCH_PHASE_CANCELLED) &&
               objc_responds(event, g_tsyms.sel_removeTouch)) {
        ((void (*)(void *, void *, void *))g_tsyms.objc_msgSend)(event, g_tsyms.sel_removeTouch, touch);
    }
}

/* At most 64 bytes per runtime class name, six parents and 16 participating
 * recognizers. Write complete lines so render-thread output cannot split them. */
static size_t touch_trace_text(char *out, const char *text) {
    size_t n = 0;
    while (n < 64 && text && text[n]) {
        out[n] = text[n];
        n++;
    }
    return n;
}

static size_t touch_trace_class(char *out, void *obj) {
    return touch_trace_text(out, obj ? g_tsyms.object_getClassName(obj) : "nil");
}

static int touch_is_switch(void *view) {
    return g_tsyms.switch_class && view &&
        ((uint8_t (*)(void *, void *, void *))g_tsyms.objc_msgSend)(
            view, g_tsyms.sel_isKind, g_tsyms.switch_class);
}

static char touch_switch_on(void *control) {
    return ((uint8_t (*)(void *, void *))g_tsyms.objc_msgSend)(control, g_tsyms.sel_isOn) ? '1' : '0';
}

static size_t touch_trace_action_fields(char *buf, void *control, void *target, const char *action) {
    size_t n = touch_trace_text(buf, " switch=");
    n += fmt_u64(buf + n, (uintptr_t)control);
    n += touch_trace_text(buf + n, " target=");
    n += touch_trace_class(buf + n, target);
    buf[n++] = '@';
    n += fmt_u64(buf + n, (uintptr_t)target);
    n += touch_trace_text(buf + n, " selector=");
    n += touch_trace_text(buf + n, action);
    return n;
}

/* One record per real UIApplication target/selector dispatch from a switch,
 * including deliveries deferred past UP. Save the names before chaining:
 * the handler can synchronously remove the target or rebuild the view. */
static uint8_t touch_trace_app_action(void *app, void *cmd, void *action, void *target,
                                     void *sender, void *event) {
    if (!g_touch_trace || !touch_is_switch(sender))
        return g_app_action_orig(app, cmd, action, target, sender, event);
    char buf[320];
    size_t n = touch_trace_text(buf, "[touch] switch-action");
    n += touch_trace_action_fields(buf + n, sender, target, g_tsyms.sel_getName(action));
    n += touch_trace_text(buf + n, " entryOn=");
    buf[n++] = touch_switch_on(sender);
    uint8_t handled = g_app_action_orig(app, cmd, action, target, sender, event);
    n += touch_trace_text(buf + n, " handled=");
    buf[n++] = handled ? '1' : '0';
    buf[n++] = '\n';
    touch_log_write(buf, n);
    return handled;
}

/* Registration is not execution. List target/selector pairs for the specific
 * event mask so a missing or unrelated action isn't counted as valueChanged. */
static void touch_trace_switch_targets(void *control) {
    void *targets = touch_get_object(control, g_tsyms.sel_registerName("allTargets"));
    void *list = touch_get_object(targets, g_tsyms.sel_allObjects);
    void *lookup = g_tsyms.sel_registerName("actionsForTarget:forControlEvent:");
    if (!objc_responds(list, g_tsyms.sel_count) || !objc_responds(control, lookup)) return;
    unsigned long (*count)(void *, void *) = g_tsyms.objc_msgSend;
    void *(*at)(void *, void *, unsigned long) = g_tsyms.objc_msgSend;
    unsigned long nt = count(list, g_tsyms.sel_count);
    int any = 0, capped = nt > 16;
    for (unsigned long i = 0; i < nt && i < 16; i++) {
        void *target = at(list, g_tsyms.sel_objectAtIndex, i);
        void *actions = ((void *(*)(void *, void *, void *, unsigned long))g_tsyms.objc_msgSend)(
            control, lookup, target, 0x1000 /* UIControlEventValueChanged */);
        unsigned long na = actions ? count(actions, g_tsyms.sel_count) : 0;
        if (na > 16) capped = 1;
        for (unsigned long j = 0; j < na && j < 16; j++) {
            void *name = at(actions, g_tsyms.sel_objectAtIndex, j);
            const char *s = touch_get_object(name, g_tsyms.sel_registerName("UTF8String"));
            char buf[320];
            size_t n = touch_trace_text(buf, "[touch] switch-registered valueChanged");
            n += touch_trace_action_fields(buf + n, control, target, s);
            buf[n++] = '\n';
            touch_log_write(buf, n);
            any = 1;
        }
    }
    if (capped) touch_log_str("[touch] switch-registered capped\n");
    else if (!any) touch_log_str("[touch] switch-registered no valueChanged selectors\n");
}

static void touch_trace_switch_state(void *control, const char *stage, uint64_t frame,
                                     void *touch, void *event) {
    char buf[320];
    size_t n = touch_trace_text(buf, "[touch] switch-state ");
    n += touch_trace_text(buf + n, stage);
    n += touch_trace_text(buf + n, " switch=");
    n += fmt_u64(buf + n, (uintptr_t)control);
    if (frame) {
        n += touch_trace_text(buf + n, " frame=");
        n += fmt_u64(buf + n, frame);
    }
    if (control) {
        n += touch_trace_text(buf + n, " isOn=");
        buf[n++] = touch_switch_on(control);
        n += touch_trace_text(buf + n, " window=");
        n += fmt_u64(buf + n, (uintptr_t)touch_get_object(control, g_tsyms.sel_window));
        uint8_t (*flag)(void *, void *) = g_tsyms.objc_msgSend;
        n += touch_trace_text(buf + n, " hidden=");
        buf[n++] = flag(control, g_tsyms.sel_registerName("isHidden")) ? '1' : '0';
        n += touch_trace_text(buf + n, " enabled=");
        buf[n++] = flag(control, g_tsyms.sel_registerName("isEnabled")) ? '1' : '0';
    }
    if (control && touch) {
        void *loc = g_tsyms.sel_registerName("locationInView:");
        void *inside = g_tsyms.sel_registerName("pointInside:withEvent:");
        touch_point_t (*location_in_view)(void *, void *, void *) = g_tsyms.objc_msgSend;
#ifdef TOUCH_HOST_TEST
        location_in_view = touch_dlsym("objc_msgSend_point"); /* FP aggregate return */
#endif
        if (location_in_view && objc_responds(touch, loc) && objc_responds(control, inside)) {
            touch_point_t pt = location_in_view(touch, loc, control);
            if (pt.x > -1e15 && pt.x < 1e15 && pt.y > -1e15 && pt.y < 1e15) {
                n += touch_trace_text(buf + n, " local1000=");
                n += fmt_milli(buf + n, pt.x);
                buf[n++] = ',';
                n += fmt_milli(buf + n, pt.y);
                n += touch_trace_text(buf + n, " inside=");
                buf[n++] = ((uint8_t (*)(void *, void *, touch_point_t, void *))g_tsyms.objc_msgSend)(
                    control, inside, pt, event) ? '1' : '0';
            }
        }
    }
    buf[n++] = '\n';
    touch_log_write(buf, n);
}

/* UIHeldAction schedules its NSTimer relative to NSDate, not the HID clock.
 * Read the actual timer just after Began and just before Ended. A frame or
 * a 20 ms gap between UITouch timestamps does not mean this timer ran. */
static size_t touch_trace_time_us(char *out, void *obj, const char *getter) {
    void *sel = g_tsyms.sel_registerName(getter);
    double (*read_seconds)(void *, void *) = g_tsyms.objc_msgSend;
#ifdef TOUCH_HOST_TEST
    read_seconds = touch_dlsym("objc_msgSend_double");
#endif
    if (read_seconds && objc_responds(obj, sel)) {
        double seconds = read_seconds(obj, sel);
        if (seconds > -1e12 && seconds < 1e12) return fmt_milli(out, seconds * 1000.0);
    }
    out[0] = '?';
    return 1;
}

static char touch_trace_flag(void *obj, const char *getter) {
    void *sel = g_tsyms.sel_registerName(getter);
    if (!objc_responds(obj, sel)) return '?';
    return ((uint8_t (*)(void *, void *))g_tsyms.objc_msgSend)(obj, sel) ? '1' : '0';
}

static void *touch_switch_long_press(void *control) {
    void *element = touch_get_object(control, g_tsyms.sel_registerName("visualElement"));
    return touch_get_object(element, g_tsyms.sel_registerName("longPress"));
}

/* A scroll-view cell can have its own long press. Match only recognizers
 * of observed switches, without sending private getters to arbitrary views. */
static void touch_trace_press_elapsed(void *press, void *cmd, void *info) {
    for (unsigned i = 0; i < ISWS_MAX_POINTERS; i++) {
        void *control = g_tsyms.objc_loadWeak(&g_switch_trace[i].weak);
        if (!control || touch_switch_long_press(control) != press) continue;
        char buf[96];
        size_t n = touch_trace_text(buf, "[touch] switch-elapsed press=");
        n += fmt_u64(buf + n, (uintptr_t)press);
        n += touch_trace_text(buf + n, " unmet=");
        buf[n++] = touch_trace_flag(press, "_hasUnmetFailureRequirements");
        buf[n++] = '\n';
        touch_log_write(buf, n);
        break;
    }
    g_press_elapsed_orig(press, cmd, info);
}

static void touch_trace_switch_press(void *control, void *touch, void *event, const char *stage) {
    void *press = touch_switch_long_press(control);
    /* 23G90: _startEnoughTimeElapsedTimer stores the action in
     * _enoughTimeElapsed; UIDelayedAction.touchWithDelay: stores its NSTimer
     * in m_timer. Look up both by name, never use a fixed object offset. */
    void *action = touch_ivar(press, "_enoughTimeElapsed");
    void *timer = touch_ivar(action, "m_timer");
    void *fire_date = touch_get_object(timer, g_tsyms.sel_registerName("fireDate"));
    char buf[384];
    size_t n = touch_trace_text(buf, "[touch] switch-press ");
    n += touch_trace_text(buf + n, stage);
    n += touch_trace_text(buf + n, " frame=");
    n += fmt_u64(buf + n, g_trace_frame);
    n += touch_trace_text(buf + n, " press=");
    n += fmt_u64(buf + n, (uintptr_t)press);
    n += touch_trace_text(buf + n, " eventUs=");
    n += touch_trace_time_us(buf + n, event, "timestamp");
    n += touch_trace_text(buf + n, " touchUs=");
    n += touch_trace_time_us(buf + n, touch, "timestamp");
    n += touch_trace_text(buf + n, " minUs=");
    n += touch_trace_time_us(buf + n, press, "minimumPressDuration");
    n += touch_trace_text(buf + n, " scheduled=");
    buf[n++] = touch_trace_flag(action, "scheduled");
    n += touch_trace_text(buf + n, " holding=");
    buf[n++] = touch_trace_flag(action, "isHolding");
    n += touch_trace_text(buf + n, " unmet=");
    buf[n++] = touch_trace_flag(press, "_hasUnmetFailureRequirements");
    n += touch_trace_text(buf + n, " remainingUs=");
    n += touch_trace_time_us(buf + n, fire_date, "timeIntervalSinceNow");
    buf[n++] = '\n';
    touch_log_write(buf, n);
}

static void *touch_trace_target(void *window, void *touch) {
    void *view = touch_get_object(touch, g_tsyms.sel_view);
    void *leaf_window = touch_get_object(view, g_tsyms.sel_window);
    void *superview = g_tsyms.sel_registerName("superview");
    char buf[768];
    size_t n = touch_trace_text(buf, "[touch] hit window=");
    n += touch_trace_class(buf + n, window);
    buf[n++] = '@';
    n += fmt_u64(buf + n, (uintptr_t)window);
    const char *match = !leaf_window ? " leaf.window=nil" :
                        leaf_window == window ? " leaf.window=same" : " leaf.window=other";
    n += touch_trace_text(buf + n, match);
    n += touch_trace_text(buf + n, " responder=");
    n += touch_trace_class(buf + n, touch_get_object(touch, g_tsyms.sel_registerName("_responder")));
    n += touch_trace_text(buf + n, " chain=");
    void *control = NULL;
    for (unsigned i = 0; i < 7; i++) {
        if (i) buf[n++] = '>';
        n += touch_trace_class(buf + n, view);
        if (!control && touch_is_switch(view)) control = view;
        if (i == 6 || !(view = touch_get_object(view, superview))) break;
    }
    buf[n++] = '\n';
    touch_log_write(buf, n);
    return control;
}

static void *touch_trace_switch_before(void *window, void *touch, void *event, uint32_t id, long phase) {
    void *prior = g_tsyms.objc_loadWeak ? g_tsyms.objc_loadWeak(&g_switch_trace[id].weak) : NULL;
    if (phase == TOUCH_PHASE_BEGAN) {
        if (prior) touch_trace_switch_state(prior, "before-next-down", 0, NULL, NULL);
        void *control = touch_trace_target(window, touch);
        g_switch_trace[id].frames_left = 0;
        if (g_tsyms.objc_loadWeak && g_tsyms.objc_storeWeak)
            g_tsyms.objc_storeWeak(&g_switch_trace[id].weak, control);
        if (control) {
            touch_trace_switch_state(control, "down", 0, touch, event);
            touch_trace_switch_targets(control);
        }
    } else if (phase == TOUCH_PHASE_ENDED && prior) {
        touch_trace_switch_state(prior, "up-before", 0, touch, event);
        return prior; /* objc_loadWeak keeps it live through this delivery's pool. */
    }
    return NULL;
}

static void touch_trace_recognizers(void *event, void *touch, long phase, const char *stage) {
    void *list = touch_get_object(touch, g_tsyms.sel_registerName("gestureRecognizers"));
    unsigned long count = 0;
    if (objc_responds(list, g_tsyms.sel_count))
        count = ((unsigned long (*)(void *, void *))g_tsyms.objc_msgSend)(list, g_tsyms.sel_count);
    void *state = g_tsyms.sel_registerName("state");
    void *lookup = g_tsyms.sel_registerName("_touchesForGestureRecognizer:");
    int has_map = objc_responds(event, lookup);
    char buf[2560];
    size_t n = touch_trace_text(buf, "[touch] gestures phase=");
    n += fmt_u64(buf + n, phase);
    buf[n++] = ' ';
    n += touch_trace_text(buf + n, stage);
    buf[n++] = '=';
    n += fmt_u64(buf + n, count);
    for (unsigned long i = 0; i < count && i < 16; i++) {
        void *g = ((void *(*)(void *, void *, unsigned long))g_tsyms.objc_msgSend)(
            list, g_tsyms.sel_objectAtIndex, i);
        buf[n++] = ' ';
        n += touch_trace_class(buf + n, touch_get_object(g, g_tsyms.sel_view));
        buf[n++] = '/';
        n += touch_trace_class(buf + n, g);
        buf[n++] = '=';
        n += fmt_u64(buf + n, ((long (*)(void *, void *))g_tsyms.objc_msgSend)(g, state));
        if (has_map) {
            void *set = ((void *(*)(void *, void *, void *))g_tsyms.objc_msgSend)(event, lookup, g);
            buf[n++] = touch_set_contains(set, touch) ? '+' : '-';
        }
    }
    buf[n++] = '\n';
    touch_log_write(buf, n);
}

/* Route C bypasses the HID fetcher. Build a UITouch at Began, resolve its
 * gesture container in the event's hit-test context, then let UIKit index
 * and dispatch it. Preserve the touch identity and UIKit's responder across
 * later phases. */
static int touch_direct_inject(void *app, void *win, uint32_t action,
                               uint32_t id, double wx, double wy,
                               uint64_t now, void *hand, void *finger) {
    void *touch_cls;
    void *event_cls;
    void *nsset_cls;
    void *touch;
    void *event;
    void *view = NULL;
    void *set = NULL;
    long phase;
    double ts;
    touch_point_t pt;
    int setters_applied = 0;
    int setters_tried = 0;
    /* 021 lane 04: per-setter flags, so the ivar fallback below knows
     * exactly which piece of touch state still needs writing. */
    int phase_ok = 0;
    int loc_ok = 0;
    int ts_ok = 0;

    if (!app || !win || id >= ISWS_MAX_POINTERS) return -1;

    if (action == ISWS_TOUCH_DOWN) phase = TOUCH_PHASE_BEGAN;
    else if (action == ISWS_TOUCH_MOVE) phase = TOUCH_PHASE_MOVED;
    else if (action == ISWS_TOUCH_UP) phase = TOUCH_PHASE_ENDED;
    else phase = TOUCH_PHASE_CANCELLED;

    touch = g_direct_touches[id];
    if (action != ISWS_TOUCH_DOWN) {
        if (!touch) {
            if (g_touch_trace) touch_log_str("[touch] direct: no touch for pointer\n");
            return -1;
        }
        /* UIKit can finish a touch during a presentation change, before
         * the presenter reports UP. Do not revive it or its cached view. */
        if (objc_responds(touch, g_tsyms.sel_phase)) {
            long prior = ((long (*)(void *, void *))g_tsyms.objc_msgSend)(touch, g_tsyms.sel_phase);
            if (prior == TOUCH_PHASE_CANCELLED || prior == TOUCH_PHASE_ENDED) {
                if (g_touch_trace) touch_log_str("[touch] direct: UIKit already finished touch\n");
                touch_direct_release(id);
                return -1;
            }
        }
    }

    touch_cls = g_tsyms.objc_getClass ? g_tsyms.objc_getClass("UITouch") : NULL;
    event_cls = g_tsyms.objc_getClass ? g_tsyms.objc_getClass("UITouchesEvent") : NULL;
    nsset_cls = g_tsyms.objc_getClass ? g_tsyms.objc_getClass("NSSet") : NULL;
    if (!touch_cls || !event_cls || !nsset_cls) {
        if (g_touch_trace) {
            touch_log_str("[touch] direct unavailable: missing UITouch/UITouchesEvent/NSSet\n");
        }
        return -1;
    }

#ifndef TOUCH_HOST_TEST
    void *kb_view = keyboard_local_hit_test(&win, &wx, &wy, action == ISWS_TOUCH_DOWN ? NULL : touch);
#else
    void *kb_view = NULL;
#endif
    pt.x = wx;
    pt.y = wy;

    if (action == ISWS_TOUCH_DOWN) {
        void *alloced = NULL;
        void *inited = NULL;
        if (g_direct_touches[id]) {
            void *old_touch = g_direct_touches[id];
            void *old_win = touch_get_object(old_touch, g_tsyms.sel_window);
            void *old_ev = (old_win && objc_responds(app, g_tsyms.sel_touchesEventForWindow))
                ? ((void *(*)(void *, void *, void *))g_tsyms.objc_msgSend)(app, g_tsyms.sel_touchesEventForWindow, old_win)
                : touch_get_object(app, g_tsyms.sel_touchesEvent);
            void *old_set = old_ev ? touch_get_object(old_ev, g_tsyms.sel_allTouches) : NULL;
            if (old_ev && touch_set_contains(old_set, old_touch) &&
                objc_responds(old_ev, g_tsyms.sel_removeTouch)) {
                if (g_tsyms.sel_setPhase && objc_responds(old_touch, g_tsyms.sel_setPhase)) {
                    ((void (*)(void *, void *, long))g_tsyms.objc_msgSend)(
                        old_touch, g_tsyms.sel_setPhase, TOUCH_PHASE_CANCELLED);
                }
                ((void (*)(void *, void *, void *))g_tsyms.objc_msgSend)(
                    old_ev, g_tsyms.sel_removeTouch, old_touch);
            }
        }
        touch_direct_release(id);
        if (g_tsyms.sel_alloc && g_tsyms.sel_init) {
            alloced = ((void *(*)(void *, void *))g_tsyms.objc_msgSend)(
                touch_cls, g_tsyms.sel_alloc);
            if (alloced) {
                inited = ((void *(*)(void *, void *))g_tsyms.objc_msgSend)(
                    alloced, g_tsyms.sel_init);
            }
        }
        if (!inited) {
            if (g_touch_trace) touch_log_str("[touch] direct unavailable: UITouch alloc/init failed\n");
            return -1;
        }
        touch = inited;
        g_direct_touches[id] = touch;
        g_direct_touch_count++;
    }

    ts = touch_timestamp_seconds(now);

    /* Apply the UITouch setters that exist. Each is guarded: on iOS 26
     * most of these were promoted to public (mob 2026-04-21 runtime
     * enumeration), but _setLocationInWindow:resetPrevious: and
     * _setHidEvent: stay private. */
    /* tried counts every registered selector, applied counts the ones
     * the touch actually responds to, so the trace line shows gaps. */
    int window_ok = 0;
    if (action == ISWS_TOUCH_DOWN) {
        window_ok = touch_set_target_field(touch_cls, touch, g_tsyms.sel_setWindow, "_window",
                                           win, &setters_tried, &setters_applied);
    }
    if (g_tsyms.sel_setPhase) {
        setters_tried++;
        if (objc_responds(touch, g_tsyms.sel_setPhase)) {
            ((void (*)(void *, void *, long))g_tsyms.objc_msgSend)(
                touch, g_tsyms.sel_setPhase, phase);
            setters_applied++;
            phase_ok = 1;
        }
    }
    if (g_tsyms.sel_setTimestamp) {
        setters_tried++;
        if (objc_responds(touch, g_tsyms.sel_setTimestamp)) {
            ((void (*)(void *, void *, double))g_tsyms.objc_msgSend)(
                touch, g_tsyms.sel_setTimestamp, ts);
            setters_applied++;
            ts_ok = 1;
        }
    }
    if (g_tsyms.sel_setLocationInWindow) {
        setters_tried++;
        if (objc_responds(touch, g_tsyms.sel_setLocationInWindow)) {
            ((void (*)(void *, void *, touch_point_t, int))g_tsyms.objc_msgSend)(
                touch, g_tsyms.sel_setLocationInWindow, pt,
                action == ISWS_TOUCH_DOWN ? 1 : 0);
            setters_applied++;
            loc_ok = 1;
        }
    }
    void *touch_window = touch_get_object(touch, g_tsyms.sel_window);
    if (g_tsyms.sel_setHidEvent) {
        setters_tried++;
        void *screen = NULL;
        if (finger && g_tsyms.set_basic_properties && g_tsyms.IOHIDEventSetFloatValue)
            screen = touch_get_object(touch_window, g_tsyms.sel_screen);
        if (screen) {
            /* As in __startNewUITouch, derive the per-contact HID, type,
             * radius and path before the gesture-container hit test. */
            g_tsyms.set_basic_properties(touch, screen, hand, finger);
            setters_applied++;
        } else if (objc_responds(touch, g_tsyms.sel_setHidEvent)) {
            ((void (*)(void *, void *, void *))g_tsyms.objc_msgSend)(
                touch, g_tsyms.sel_setHidEvent, finger);
            setters_applied++;
        }
    }
    /* Both are DOWN-only: later phases keep the contact's start time. */
    if (action == ISWS_TOUCH_DOWN) {
        if (g_tsyms.sel_setIsFirstTouchForView) {
            setters_tried++;
            if (objc_responds(touch, g_tsyms.sel_setIsFirstTouchForView)) {
                ((void (*)(void *, void *, uint8_t))g_tsyms.objc_msgSend)(
                    touch, g_tsyms.sel_setIsFirstTouchForView, 1);
                setters_applied++;
            }
        }
        if (g_tsyms.sel_setInitialTouchTimestamp) {
            setters_tried++;
            if (objc_responds(touch, g_tsyms.sel_setInitialTouchTimestamp)) {
                ((void (*)(void *, void *, double))g_tsyms.objc_msgSend)(
                    touch, g_tsyms.sel_setInitialTouchTimestamp, ts);
                setters_applied++;
            }
        }
    }
    /* 021 lane 04: scalar ivar fallbacks. When a setter above did not
     * respond, write the same state straight into the ivar so the
     * touch still carries the right phase/location at sendEvent:
     * time. The window re-hit-tests Began touches from
     * locationInWindow, so a touch whose location setter never ran
     * is hit-tested at (0,0) and its touchesBegan: goes to the wrong
     * view; a touch whose phase setter never ran reads Began on
     * every phase, so endTracking: never runs. Ivar writes do NOT
     * count toward setters_applied (that line counts ObjC setter
     * calls); the trace line below names them separately. The
     * _setIsFirstTouchForView: / setInitialTouchTimestamp: setters
     * have no fallback: they feed gesture timing, not UIControl
     * tracking. */
    int ivar_phase = 0, ivar_loc = 0, ivar_ts = 0, ivar_tap = 0;
    {
        if (!phase_ok) {
            ivar_phase = touch_set_touch_scalar_ivar(touch_cls, touch, "_phase", &phase, sizeof(phase));
        }
        if (!loc_ok) {
            touch_point_t prev_pt;
            if (action == ISWS_TOUCH_DOWN) {
                prev_pt = pt;
            } else {
                prev_pt.x = g_direct_prev_x[id];
                prev_pt.y = g_direct_prev_y[id];
            }
            ivar_loc = touch_set_touch_scalar_ivar(touch_cls, touch, "_locationInWindow", &pt, sizeof(pt));
            if (ivar_loc) {
                touch_set_touch_scalar_ivar(touch_cls, touch, "_previousLocationInWindow", &prev_pt, sizeof(prev_pt));
            }
        }
        if (!ts_ok) {
            ivar_ts = touch_set_touch_scalar_ivar(touch_cls, touch, "_timestamp", &ts, sizeof(ts));
        }
        /* Remember this phase's location for the next phase's previous. */
        g_direct_prev_x[id] = pt.x;
        g_direct_prev_y[id] = pt.y;
    }
    void *target_win = touch_window ? touch_window : win;
    void *other_touches[ISWS_MAX_POINTERS];
    uint32_t other_count = 0;
    for (uint32_t i = 0; i < ISWS_MAX_POINTERS; i++) {
        void *other;
        if (i == id) continue;
        other = g_direct_touches[i];
        if (!other) continue;
        if (objc_responds(other, g_tsyms.sel_phase)) {
            long other_phase = ((long (*)(void *, void *))g_tsyms.objc_msgSend)(
                other, g_tsyms.sel_phase);
            if (other_phase == TOUCH_PHASE_ENDED || other_phase == TOUCH_PHASE_CANCELLED) {
                touch_direct_release(i);
                continue;
            }
        }
        if (touch_get_object(other, g_tsyms.sel_window) != target_win) continue;
        if (g_tsyms.sel_setPhase && objc_responds(other, g_tsyms.sel_setPhase)) {
            ((void (*)(void *, void *, long))g_tsyms.objc_msgSend)(
                other, g_tsyms.sel_setPhase, TOUCH_PHASE_STATIONARY);
        } else {
            long st = TOUCH_PHASE_STATIONARY;
            touch_set_touch_scalar_ivar(touch_cls, other, "_phase", &st, sizeof(st));
        }
        other_touches[other_count++] = other;
    }
    void *kev = touch_prepare_shared_event(app, target_win, hand, other_count > 0);
    int hit_found = 1;
    if (action == ISWS_TOUCH_DOWN) {
        /* A window's hitTest:withEvent: returns a UIView. UIKit's event
         * hit test also establishes _UICurrentHitTestContext and asks that
         * view and the event observers for the final gesture container. */
        if (kev && window_ok && g_tsyms.rehit_test) {
            view = g_tsyms.rehit_test(touch, kev, 1);
            if (!view) view = kb_view;
        } else if (kb_view) {
            view = kb_view;
        } else {
            if (objc_responds(win, g_tsyms.sel_hitTest)) {
                view = ((void *(*)(void *, void *, touch_point_t, void *))g_tsyms.objc_msgSend)(
                    win, g_tsyms.sel_hitTest, pt, kev);
            }
            if (!view) {
                hit_found = 0;
                view = win;
            }
        }
        touch_set_target_field(touch_cls, touch, g_tsyms.sel_setView, "_view",
                               view, &setters_tried, &setters_applied);
    }
    view = touch_get_object(touch, g_tsyms.sel_view);
    unsigned long taps = touch_tap_count(action, id, pt, win == touch_window ? win : NULL, hit_found ? view : NULL);
    if (g_tsyms.sel_setTapCount) setters_tried++;
    if (objc_responds(touch, g_tsyms.sel_setTapCount)) {
        ((void (*)(void *, void *, unsigned long))g_tsyms.objc_msgSend)(touch, g_tsyms.sel_setTapCount, taps);
        setters_applied++;
    } else {
        ivar_tap = touch_set_touch_scalar_ivar(touch_cls, touch, "_tapCount", &taps, sizeof(taps));
        if (!ivar_tap) touch_tap_reset("tapCount unavailable");
    }
    int ivar_any = ivar_phase || ivar_loc || ivar_ts || ivar_tap;
    if (ivar_any && g_touch_trace) {
        char ibuf[64];
        size_t ipos = 0;
        const char *ip = "[touch] direct ivar phase=";
        for (size_t i = 0; ip[i]; i++) ibuf[ipos++] = ip[i];
        ibuf[ipos++] = ivar_phase ? '1' : '0';
        ip = " loc=";
        for (size_t i = 0; ip[i]; i++) ibuf[ipos++] = ip[i];
        ibuf[ipos++] = ivar_loc ? '1' : '0';
        ip = " ts=";
        for (size_t i = 0; ip[i]; i++) ibuf[ipos++] = ip[i];
        ibuf[ipos++] = ivar_ts ? '1' : '0';
        ip = " tap=";
        for (size_t i = 0; ip[i]; i++) ibuf[ipos++] = ip[i];
        ibuf[ipos++] = ivar_tap ? '1' : '0';
        ibuf[ipos++] = '\n';
        touch_log_write(ibuf, ipos);
    }
    /* 020 lane 02: read the window/view back through the public getters
     * and trace-log the result. sendEvent: routes a UITouchesEvent to
     * touch.window; win=0 here means the event will be dropped exactly
     * like the 052 HID event, and view=win means hit-testing found no
     * subview (the tab tap would miss the tab bar). */
    if (g_touch_trace) {
        void *rb_win = NULL;
        void *rb_view = NULL;
        if (g_tsyms.sel_window && objc_responds(touch, g_tsyms.sel_window)) {
            rb_win = ((void *(*)(void *, void *))g_tsyms.objc_msgSend)(
                touch, g_tsyms.sel_window);
        }
        if (g_tsyms.sel_view && objc_responds(touch, g_tsyms.sel_view)) {
            rb_view = ((void *(*)(void *, void *))g_tsyms.objc_msgSend)(
                touch, g_tsyms.sel_view);
        }
        {
            char vbuf[64];
            size_t vpos = 0;
            const char *vp = "[touch] direct win=";
            for (size_t i = 0; vp[i]; i++) vbuf[vpos++] = vp[i];
            vbuf[vpos++] = rb_win ? '1' : '0';
            vp = " view=";
            for (size_t i = 0; vp[i]; i++) vbuf[vpos++] = vp[i];
            if (!rb_view) {
                vp = "nil";
            } else if (rb_view == win) {
                vp = "win";
            } else {
                vp = "subview";
            }
            for (size_t i = 0; vp[i]; i++) vbuf[vpos++] = vp[i];
            vbuf[vpos++] = '\n';
            touch_log_write(vbuf, vpos);
        }
    }
    /* 021 lane 04: read the touch state back through the ivar offsets
     * and log it, so the next device run proves what UIKit actually
     * received (phase, location in milli-points). A mismatch against
     * the intended phase/location names the setter that lied.
     * Skipped silently when the ivar lookup fails. */
    if (g_touch_trace && g_tsyms.class_getInstanceVariable && g_tsyms.ivar_getOffset) {
        void *ivp = g_tsyms.class_getInstanceVariable(touch_cls, "_phase");
        void *ivl = g_tsyms.class_getInstanceVariable(touch_cls, "_locationInWindow");
        if (ivp && ivl) {
            long offp = g_tsyms.ivar_getOffset(ivp);
            long offl = g_tsyms.ivar_getOffset(ivl);
            if (offp >= 0 && offl >= 0) {
                long rb_phase = *(long *)((char *)touch + offp);
                touch_point_t rb_loc = *(touch_point_t *)((char *)touch + offl);
                char rbuf[96];
                size_t rpos = 0;
                const char *rp = "[touch] direct readback phase=";
                for (size_t i = 0; rp[i]; i++) rbuf[rpos++] = rp[i];
                rpos += fmt_u64(rbuf + rpos, (uint64_t)rb_phase);
                rp = " loc=";
                for (size_t i = 0; rp[i]; i++) rbuf[rpos++] = rp[i];
                rpos += fmt_milli(rbuf + rpos, rb_loc.x);
                rbuf[rpos++] = ',';
                rpos += fmt_milli(rbuf + rpos, rb_loc.y);
                rbuf[rpos++] = '\n';
                touch_log_write(rbuf, rpos);
            }
        }
    }
    if (setters_applied == 0 && !ivar_any) {
        if (g_touch_trace) touch_log_str("[touch] direct unavailable: no UITouch setters or ivars resolved\n");
        return -1;
    }

    /* _addTouch: indexes the resolved responder and its gesture recognizers.
     * Keep all other currently-down fingers in the same window attached with
     * UITouchPhaseStationary so multi-touch gestures see all active contacts. */
    if (kev) {
        void *existing_set = touch_get_object(kev, g_tsyms.sel_allTouches);
        for (uint32_t k = 0; k < other_count; k++) {
            if (!touch_set_contains(existing_set, other_touches[k])) {
                ((void (*)(void *, void *, void *, int))g_tsyms.objc_msgSend)(
                    kev, g_tsyms.sel_addTouch, other_touches[k], 0);
            }
        }
        if (!touch_set_contains(existing_set, touch)) {
            ((void (*)(void *, void *, void *, int))g_tsyms.objc_msgSend)(
                kev, g_tsyms.sel_addTouch, touch, 0);
        }
        int trace_gestures = g_touch_trace && g_tsyms.object_getClassName && phase != TOUCH_PHASE_MOVED;
        void *ending_switch = NULL;
        if (g_touch_trace) {
            touch_log_str("[touch] direct kif sendEvent view=");
            if (g_tsyms.object_getClassName && view) touch_log_str(g_tsyms.object_getClassName(view));
            touch_log_str(" phase=");
            touch_log_str(phase == TOUCH_PHASE_BEGAN ? "began" : phase == TOUCH_PHASE_ENDED ? "ended" : "other");
            touch_log_str("\n");
        }
        if (trace_gestures) {
            ending_switch = touch_trace_switch_before(win, touch, kev, id, phase);
            touch_trace_recognizers(kev, touch, phase, "before");
        }
        if (ending_switch) touch_trace_switch_press(ending_switch, touch, kev, "up-before");
        touch_send_direct_event(app, kev, touch, phase, id);
        if (trace_gestures && phase == TOUCH_PHASE_BEGAN && g_tsyms.objc_loadWeak) {
            void *control = g_tsyms.objc_loadWeak(&g_switch_trace[id].weak);
            if (control) touch_trace_switch_press(control, touch, kev, "down-after");
        }
        if (ending_switch) {
            touch_trace_switch_state(ending_switch, "up-after", 0, NULL, NULL);
            g_switch_trace[id].frames_left = 10;
        }
        if (trace_gestures) touch_trace_recognizers(kev, touch, phase, "after");
        if (g_touch_trace) touch_log_direct_setters(phase, setters_applied, setters_tried);
        if (phase == TOUCH_PHASE_ENDED && view && g_touch_tap_hack) {
            /* Legacy opt-in; real UIControl tracking normally fires the action. */
            void *ctl_cls = g_tsyms.objc_getClass("UIControl");
            void *s_kind = g_tsyms.sel_registerName("isKindOfClass:");
            void *s_sup = g_tsyms.sel_registerName("superview");
            void *s_fire = g_tsyms.sel_registerName("sendActionsForControlEvents:");
            void *v = view;
            for (int depth = 0; v && depth < 8; depth++) {
                if (((int (*)(void *, void *, void *))g_tsyms.objc_msgSend)(v, s_kind, ctl_cls) & 1) {
                    if (g_touch_trace) touch_log_str("[touch] direct fire TouchUpInside\n");
                    ((void (*)(void *, void *, unsigned long))g_tsyms.objc_msgSend)(v, s_fire, 1ul << 6);
                    break;
                }
                if (!objc_responds(v, s_sup)) break;
                v = ((void *(*)(void *, void *))g_tsyms.objc_msgSend)(v, s_sup);
            }
        }
        touch_finish_shared_event(kev, touch);
        return 0;
    }
    if (g_touch_trace) touch_log_str("[touch] direct kif unavailable\n");

    if (!g_tsyms.sel_alloc || !g_tsyms.sel_init) return -1;
    event = ((void *(*)(void *, void *))g_tsyms.objc_msgSend)(event_cls, g_tsyms.sel_alloc);
    if (event) {
        event = ((void *(*)(void *, void *))g_tsyms.objc_msgSend)(event, g_tsyms.sel_init);
    }
    if (!event) {
        if (g_touch_trace) touch_log_str("[touch] direct unavailable: UITouchesEvent alloc/init failed\n");
        return -1;
    }

    if (other_count > 0 && g_tsyms.sel_setWithObjectsCount &&
        objc_responds(nsset_cls, g_tsyms.sel_setWithObjectsCount)) {
        void *all_touches[ISWS_MAX_POINTERS];
        for (uint32_t k = 0; k < other_count; k++) all_touches[k] = other_touches[k];
        all_touches[other_count] = touch;
        set = ((void *(*)(void *, void *, void **, unsigned long))g_tsyms.objc_msgSend)(
            nsset_cls, g_tsyms.sel_setWithObjectsCount, all_touches,
            (unsigned long)(other_count + 1u));
    }
    if (!set && g_tsyms.sel_setWithObject) {
        set = ((void *(*)(void *, void *, void *))g_tsyms.objc_msgSend)(
            nsset_cls, g_tsyms.sel_setWithObject, touch);
    }
    if (!set) {
        if (g_touch_trace) touch_log_str("[touch] direct unavailable: NSSet setWithObject: failed\n");
        return -1;
    }

    /* Attach the touches set to the event. Prefer the _touches ivar,
     * then _setTouches:, then setTouches:. [guess] on all three names. */
    {
        int attached = 0;
        if (g_tsyms.class_getInstanceVariable && g_tsyms.object_setIvar) {
            void *iv = g_tsyms.class_getInstanceVariable(event_cls, "_touches");
            if (iv) {
                g_tsyms.object_setIvar(event, iv, set);
                /* 067 lane 04: object_setIvar does not retain. The set
                 * is autoreleased and touch_inject pops its pool after
                 * delivery, which freed the set and left event._touches
                 * dangling. Retain it so it outlives the pool; the event
                 * is leaked and never freed, so this retain matches the
                 * event's lifetime. */
                {
                    void *s_ret = g_tsyms.sel_registerName("retain");
                    ((void *(*)(void *, void *))g_tsyms.objc_msgSend)(set, s_ret);
                }
                attached = 1;
            }
        }
        if (!attached && g_tsyms.sel_setTouchesPriv &&
            objc_responds(event, g_tsyms.sel_setTouchesPriv)) {
            ((void (*)(void *, void *, void *))g_tsyms.objc_msgSend)(
                event, g_tsyms.sel_setTouchesPriv, set);
            attached = 1;
        }
        if (!attached && g_tsyms.sel_setTouches &&
            objc_responds(event, g_tsyms.sel_setTouches)) {
            ((void (*)(void *, void *, void *))g_tsyms.objc_msgSend)(
                event, g_tsyms.sel_setTouches, set);
            attached = 1;
        }
        if (!attached) {
            if (g_touch_trace) touch_log_str("[touch] direct unavailable: no way to attach touches to event\n");
            return -1;
        }
    }

    if (g_tsyms.sel_setEventTimestamp &&
        objc_responds(event, g_tsyms.sel_setEventTimestamp)) {
        ((void (*)(void *, void *, double))g_tsyms.objc_msgSend)(
            event, g_tsyms.sel_setEventTimestamp, ts);
    }

    if (!g_tsyms.sel_sendEvent) return -1;
    touch_send_direct_event(app, event, touch, phase, id);

    if (g_touch_trace) touch_log_direct_setters(phase, setters_applied, setters_tried);

    return 0;
}

/* Route D (default, 020): the 052 combined delivery path.
 *
 * Why this exists: route A is dead on device (019 round 1). The
 * wrapper _receiveHIDEvent: only enqueues onto the fetch thread; the
 * block that would run _receiveHIDEventInternal: never executes here
 * (no HID source feeds the fetch thread's runloop), so the event sits
 * in _incomingHIDEventsFiltered forever (trace: "queue filtered=0
 * raw=-") and nothing ever reaches sendEvent:. The 052 build called
 * _receiveHIDEventInternal: directly and DID reach sendEvent: (36x,
 * touch count 1), so this path does the same, synchronously on the
 * main thread where touch_inject already runs, then drives the rest of
 * the chain by hand:
 *   1. _receiveHIDEventInternal: (pinned address) on the main thread.
 *      This is the call that enqueues the event into the fetcher's
 *      filtered queue and notifies the dispatcher; the wrapper differs
 *      only in that it performs this call asynchronously on the fetch
 *      thread instead of here.
 *   2. Signal the dispatcher's _mainRunLoopCFSource and wake the main
 *      runloop, so the main runloop source that would normally drain
 *      the queue is serviced even though nothing else signals it.
 *   3. drainEventsIntoEnvironment: directly, moving the filtered
 *      events into the UIEventEnvironment.
 *   4. processEventQueue(env, 4) directly. This is the step old route
 *      B was missing: the drain only moves events into the
 *      environment's queue; processEventQueue is what pulls them out
 *      and dispatches them to -[UIApplication sendEvent:].
 *   5. If the sendEvent: hook counted no delivery for this phase, run
 *      route C (direct UITouchesEvent) for the same phase. The count
 *      is read through the hook installed by install_sendevent_hook,
 *      which runs in every mode for exactly this reason.
 *
 * What this does NOT do: it does not assign the touch a window. If
 * sendEvent: fires but -[UIWindow sendEvent:] never runs and the tab
 * does not switch, the event died downstream (hit-test / context id);
 * that is lane 02's territory, and the fallback deliberately does not
 * trigger then, because sendEvent: DID fire. Return the direct delivery
 * status, or -1 when UIKit owns this phase.
 */
static int touch_deliver_combined(void *app, void *fetcher, void *win,
                                  void *parent, void *finger, uint32_t action, uint32_t id,
                                  double wx, double wy, uint64_t now) {
    uint64_t seq_before = __atomic_load_n(&g_sendevent_count, __ATOMIC_RELAXED);
    void *disp;
    void *env;

    if (g_tsyms.receive_internal) {
        g_tsyms.receive_internal(fetcher, parent);
        if (g_touch_trace) {
            touch_log_str("[touch] internal receive\n");
            touch_log_queue_counts(fetcher);
        }
    } else if (g_tsyms.sel_receiveHIDEvent &&
               objc_responds(fetcher, g_tsyms.sel_receiveHIDEvent)) {
        ((void (*)(void *, void *, void *))g_tsyms.objc_msgSend)(
            fetcher, g_tsyms.sel_receiveHIDEvent, parent);
        if (g_touch_trace) {
            touch_log_str("[touch] internal receive (direct fn absent)\n");
            touch_log_queue_counts(fetcher);
        }
    }

    disp = touch_ivar(app, "_eventDispatcher");
    if (!disp) disp = touch_ivar(fetcher, "_eventDispatcher");
#ifndef TOUCH_HOST_TEST
    if (!disp && fetcher) disp = *(void **)((char *)fetcher + 24);
#endif
    if (disp) {
        void *src = touch_ivar(disp, "_mainRunLoopCFSource");
        void *rl = touch_ivar(disp, "_mainRunLoop");
#ifndef TOUCH_HOST_TEST
        /* Unverified fallback offsets (finding 6); trace-log when used. */
        if (!src) {
            src = *(void **)((char *)disp + 32);
            if (src && g_touch_trace) touch_log_str("[touch] src via offset +32\n");
        }
        if (!rl) {
            rl = *(void **)((char *)disp + 40);
            if (rl && g_touch_trace) touch_log_str("[touch] rl via offset +40\n");
        }
#endif
        if (!rl && g_tsyms.CFRunLoopGetMain) {
            rl = g_tsyms.CFRunLoopGetMain();
        }
        if (src && g_tsyms.CFRunLoopSourceSignal) {
            g_tsyms.CFRunLoopSourceSignal(src);
            if (rl && g_tsyms.CFRunLoopWakeUp) {
                g_tsyms.CFRunLoopWakeUp(rl);
            }
            if (g_touch_trace) {
                touch_log_str("[touch] source signalled\n");
            }
        }
        env = touch_ivar(disp, "_environment");
#ifndef TOUCH_HOST_TEST
        if (!env) {
            env = *(void **)((char *)disp + 8);
            if (env && g_touch_trace) touch_log_str("[touch] env via offset +8\n");
        }
#endif
        if (env && g_tsyms.drain_events) {
            g_tsyms.drain_events(fetcher, env);
        }
        if (env && g_tsyms.process_event_queue) {
            g_tsyms.process_event_queue(env, 4);
            if (g_touch_trace) {
                touch_log_str("[touch] processEventQueue\n");
            }
        }
    }

    /* Fallback to route C when the HID chain dropped the event: no
     * sendEvent: delivery was observed for this phase. When sendEvent:
     * fired, the event is UIKit's problem from here on (lane 02) and
     * no fallback runs, even if the tab does not switch. */
    if (__atomic_load_n(&g_sendevent_count, __ATOMIC_RELAXED) == seq_before && win) {
        if (g_touch_trace) {
            touch_log_str("[touch] combined: no sendEvent, falling back to direct\n");
        }
        return touch_direct_inject(app, win, action, id, wx, wy, now, parent, finger);
    }
    return -1;
}

void touch_inject(void *ctx) {
    double win_w;
    double win_h;
    double wx;
    double wy;
    uint32_t id;
    uint32_t action;
    uint32_t named_mask = 0;
    uint32_t named_range = 0;
    uint32_t named_touch = 0;
    double named_pressure = 0.0;
    uint32_t parent_mask = 0;
    uint32_t any_touch = 0;
    int leaving = 0;
    int direct_status = -1;
    void *pool = NULL;
    void *app_cls;
    void *app;
    void *fetcher;
    void *win;
    uint32_t ctx_id = 0;
    uint64_t now;
    void *parent;
    void *finger = NULL;

    if (!ctx) return;
    const touch_slot_t local = *(const touch_slot_t *)ctx;

    id = local.pointer_id;
    action = local.action;
    if (id >= ISWS_MAX_POINTERS || action > ISWS_TOUCH_CANCEL) return;
    touch_tap_observe(&local);
    /* The tap's action may start an animation in this turn: stamp it now. */
    lsk_cadisplay_publish_model_time_now();

    if (ensure_inject_syms() != 0) {
        if (!g_logged_missing_syms) {
            g_logged_missing_syms = 1;
            touch_log_str("[touch] inject unavailable: missing IOKit/ObjC symbols\n");
        }
        return;
    }

    get_window_size(&win_w, &win_h);
    wx = local.norm_x * win_w;
    wy = local.norm_y * win_h;

    if (action != ISWS_TOUCH_DOWN && !g_fingers[id].active) return;
    if (action == ISWS_TOUCH_MOVE && g_fingers[id].wx == wx && g_fingers[id].wy == wy) return;
    now = touch_sample_ticks(&local);

    if (action == ISWS_TOUCH_DOWN) {
        g_fingers[id].active = 1;
        g_fingers[id].wx = wx;
        g_fingers[id].wy = wy;
        named_mask = TOUCH_MASK_RANGE | TOUCH_MASK_TOUCH | TOUCH_MASK_POSITION;
        named_range = 1;
        named_touch = 1;
        named_pressure = 1.0;
    } else if (action == ISWS_TOUCH_MOVE) {
        g_fingers[id].wx = wx;
        g_fingers[id].wy = wy;
        named_mask = TOUCH_MASK_POSITION;
        named_range = 1;
        named_touch = 1;
        named_pressure = 1.0;
    } else if (action == ISWS_TOUCH_UP) {
        g_fingers[id].wx = wx;
        g_fingers[id].wy = wy;
        named_mask = TOUCH_MASK_RANGE | TOUCH_MASK_TOUCH;
        named_range = 0;
        named_touch = 0;
        named_pressure = 0.0;
        leaving = 1;
    } else { /* ISWS_TOUCH_CANCEL */
        g_fingers[id].wx = wx;
        g_fingers[id].wy = wy;
        named_mask = TOUCH_MASK_CANCEL | TOUCH_MASK_RANGE | TOUCH_MASK_TOUCH;
        named_range = 0;
        named_touch = 0;
        named_pressure = 0.0;
        leaving = 1;
    }

    /* The slot carries normalized coordinates; keep the window-point
     * copies for the log line and the direct path's hit test, and the
     * normalized copies for the HID event constructors (finding 1). */
    g_fingers[id].nx = local.norm_x;
    g_fingers[id].ny = local.norm_y;

    for (uint32_t i = 0; i < ISWS_MAX_POINTERS; i++) {
        if (!g_fingers[i].active) continue;
        if (i == id) {
            parent_mask |= named_mask;
            if (named_touch) any_touch = 1;
        } else {
            parent_mask |= (TOUCH_MASK_RANGE | TOUCH_MASK_TOUCH);
            any_touch = 1;
        }
    }

    if (g_tsyms.objc_autoreleasePoolPush) {
        pool = g_tsyms.objc_autoreleasePoolPush();
    }

    app_cls = g_tsyms.objc_getClass("UIApplication");
    if (!app_cls || !objc_responds(app_cls, g_tsyms.sel_sharedApplication)) {
        goto out_clear;
    }
    app = ((void *(*)(void *, void *))g_tsyms.objc_msgSend)(
        app_cls, g_tsyms.sel_sharedApplication);
    if (!app) goto out_clear;

    install_sendevent_hook(app);

    fetcher = touch_find_fetcher(app);
    if (!fetcher) {
        if (!g_logged_missing_fetcher) {
            g_logged_missing_fetcher = 1;
            touch_log_str("[touch] UIEventFetcher unavailable\n");
        }
        goto out_clear;
    }

    win = touch_find_window(app);
    /* 020 lane 02: resolve the context id from the layer CAContext
     * first (see touch_resolve_context_id); [win _contextId] alone
     * returned per-run garbage on device (0x9e8fe2a3 / 0xdc438f25). */
    ctx_id = touch_resolve_context_id(win);

    /* Coordinates are NORMALIZED [0,1] (finding 1): UIKit multiplies by
     * the screen size when it builds a UITouch. The old code passed window
     * points (107, 791) here, which put the touch far outside every view. */
    parent = g_tsyms.IOHIDEventCreateDigitizerEvent(
        NULL, now, TOUCH_TRANSDUCER_HAND, 0, 0,
        parent_mask, 0,
        local.norm_x, local.norm_y, 0.0, 0.0, 0.0,
        1, any_touch,
        TOUCH_OPT_COLLECTION | TOUCH_OPT_DISP_INTEG);
    if (!parent) goto out_clear;

    if (g_tsyms.IOHIDEventSetIntegerValue) {
        g_tsyms.IOHIDEventSetIntegerValue(parent, TOUCH_FIELD_DISP_INTEG, 1);
        /* The 0xb0005 context-id field is an unconfirmed [guess] that
         * collides with the transducerType slot (the 23G90 touch pipeline
         * section 3.5); 019 wrote it unconditionally, which may corrupt
         * the event. Only write it when IOSWINE_TOUCH_CTX_FIELD=1.
         * The context id itself goes through BKSHIDEventSetDigitizerInfo
         * below (the WebKit/Chromium shape). */
        if (g_ctx_field && ctx_id != 0) {
            g_tsyms.IOHIDEventSetIntegerValue(parent, TOUCH_FIELD_CONTEXT_ID, (int64_t)ctx_id);
        }
    }
    /* Stamp the context id the way backboardd does (052 did this; 019
     * dropped it). WebKit ASSERTs the id is non-zero; pass 0 through
     * only by not calling when ctx_id is 0. */
    if (ctx_id != 0 && g_tsyms.BKSHIDEventSetDigitizerInfo) {
        g_tsyms.BKSHIDEventSetDigitizerInfo(parent, ctx_id, 0, 0, NULL,
                                            touch_timestamp_seconds(now), 1.0f);
    }
    if (g_tsyms.IOHIDEventSetSenderID) {
        g_tsyms.IOHIDEventSetSenderID(parent, touch_choose_sender_id(ctx_id));
    }

    for (uint32_t i = 0; i < ISWS_MAX_POINTERS; i++) {
        uint32_t fmask;
        uint32_t frange;
        uint32_t ftouch;
        double fpressure;
        double fx;
        double fy;
        void *child;

        if (!g_fingers[i].active) continue;
        if (i == id) {
            fmask = named_mask;
            frange = named_range;
            ftouch = named_touch;
            fpressure = named_pressure;
            fx = local.norm_x;
            fy = local.norm_y;
        } else {
            fmask = TOUCH_MASK_RANGE | TOUCH_MASK_TOUCH;
            frange = 1;
            ftouch = 1;
            fpressure = 1.0;
            fx = g_fingers[i].nx;
            fy = g_fingers[i].ny;
        }

        child = g_tsyms.IOHIDEventCreateDigitizerFingerEvent(
            NULL, now, i, i + 2u /* distinct per-finger _pathIdentity (2..11) */, fmask,
            fx, fy, 0.0, fpressure, 0.0,
            frange, ftouch, TOUCH_OPT_DISP_INTEG);
        if (child) {
            /* No contact ellipse on the presenter wire. IOKit's default
             * is 5.0 on each axis; UIKit interprets these as fractions of
             * the display, not points. Zero selects its point-touch fallback. */
            if (g_tsyms.IOHIDEventSetFloatValue) {
                g_tsyms.IOHIDEventSetFloatValue(child, TOUCH_FIELD_MAJOR_RADIUS, 0.0);
                g_tsyms.IOHIDEventSetFloatValue(child, TOUCH_FIELD_MINOR_RADIUS, 0.0);
            }
            if (g_tsyms.IOHIDEventSetIntegerValue) {
                g_tsyms.IOHIDEventSetIntegerValue(child, TOUCH_FIELD_DISP_INTEG, 1);
                if (g_ctx_field && ctx_id != 0) {
                    g_tsyms.IOHIDEventSetIntegerValue(child, TOUCH_FIELD_CONTEXT_ID, (int64_t)ctx_id);
                }
            }
            g_tsyms.IOHIDEventAppendEvent(parent, child, 0);
            if (i == id) finger = child; /* keep the create reference through delivery */
            else g_tsyms.CFRelease(child);
        }
    }

    if (leaving) {
        g_fingers[id].active = 0;
        g_fingers[id].wx = 0.0;
        g_fingers[id].wy = 0.0;
        g_fingers[id].nx = 0.0;
        g_fingers[id].ny = 0.0;
    }

    /* 1. Diagnostic stage: fetcher thread presence */
    void *fetch_rl = touch_ivar(fetcher, "_cfRunLoop");
    int thread_present = (fetch_rl != NULL);
    if (g_touch_trace) {
        char tbuf[64];
        size_t tpos = 0;
        const char *tp = "[touch] fetcher thread present? ";
        for (size_t i = 0; tp[i]; i++) tbuf[tpos++] = tp[i];
        tbuf[tpos++] = thread_present ? '1' : '0';
        tbuf[tpos++] = '\n';
        touch_log_write(tbuf, tpos);
    }

    touch_log_event(action, id, wx, wy);
    if (g_touch_trace) {
        touch_log_detail(action, id, local.norm_x, local.norm_y,
                         local.timestamp_ns);
    }

    /* Install the window handoff and any requested dispatcher diagnostics
     * before the first event reaches UIKit. */
    {
        void *disp0 = touch_ivar(app, "_eventDispatcher");
        if (!disp0) disp0 = touch_ivar(fetcher, "_eventDispatcher");
        install_pipeline_hooks(app, fetcher, disp0);
    }

    if (!g_touch_direct && action == ISWS_TOUCH_DOWN) touch_down_handoff(id);
    if (g_touch_direct) {
        /* Route C: direct UITouchesEvent + sendEvent:, bypassing the HID
         * layer and the _UIEventDeferringManager entirely. */
        direct_status = touch_direct_inject(app, win, action, id, wx, wy, now, parent, finger);
    } else if (g_touch_queue) {
        /* Route A (IOSWINE_TOUCH_QUEUE=1): the thread-safe
         * _receiveHIDEvent: wrapper. It retains the event and performs
         * the block onto the fetch thread, which runs
         * _receiveHIDEventInternal:, signals the dispatcher, and the
         * main runloop source drains into the environment. No manual
         * signal or drain here: they would run before the fetch-thread
         * block executes and drain an empty queue (finding 2). Kept
         * only for A/B comparison: DEAD ON DEVICE (019 round 1), every
         * event queued and nothing ever reached sendEvent:. */
        if (g_tsyms.sel_receiveHIDEvent &&
            objc_responds(fetcher, g_tsyms.sel_receiveHIDEvent)) {
            ((void (*)(void *, void *, void *))g_tsyms.objc_msgSend)(
                fetcher, g_tsyms.sel_receiveHIDEvent, parent);
            if (g_touch_trace) {
                touch_log_str("[touch] queued via _receiveHIDEvent:\n");
                touch_log_queue_counts(fetcher);
            }
        } else if (g_tsyms.receive_internal) {
            g_tsyms.receive_internal(fetcher, parent);
            if (g_touch_trace) {
                touch_log_str("[touch] internal receive (wrapper absent)\n");
                touch_log_queue_counts(fetcher);
            }
        }
    } else {
        /* Route D (default, 020): the 052 combined path.
         * IOSWINE_TOUCH_INTERNAL=1 also selects this path (old route B
         * name kept as an alias); route B was this same sequence minus
         * processEventQueue and minus the sendEvent fallback. */
        direct_status = touch_deliver_combined(app, fetcher, win, parent, finger, action, id, wx, wy, now);
    }

    if (finger) g_tsyms.CFRelease(finger);
    g_tsyms.CFRelease(parent);
    if (action != ISWS_TOUCH_CANCEL) snapshot_request_interaction_frame();
    goto out_pool;

out_clear:
    if (leaving) {
        g_fingers[id].active = 0;
        g_fingers[id].wx = 0.0;
        g_fingers[id].wy = 0.0;
        g_fingers[id].nx = 0.0;
        g_fingers[id].ny = 0.0;
    }
out_pool:
    if (direct_status != 0) touch_tap_reset("no direct delivery");
    if (leaving) touch_direct_release(id);
    if (pool && g_tsyms.objc_autoreleasePoolPop) {
        g_tsyms.objc_autoreleasePoolPop(pool);
    }
}

/* ------------------------------------------------------------------ */
/* Queue posting & background socket reader thread                    */
/* ------------------------------------------------------------------ */

/* Inspect the live fingers at the barrier, before any subsequent DOWN. */
static void touch_cancel_all_on_main(void) {
    touch_tap_reset("focus loss/disconnect"); /* also separates two lifted taps */
    for (uint32_t i = 0; i < ISWS_MAX_POINTERS; i++) {
        if (!g_fingers[i].active) continue;
        touch_slot_t cancel = {
            .action = ISWS_TOUCH_CANCEL,
            .pointer_id = i,
            .pointer_count = 1,
            .norm_x = g_fingers[i].nx,
            .norm_y = g_fingers[i].ny,
        };
        touch_inject(&cancel);
        g_cancel_all_sent++;
    }
}

static void touch_keyboard_on_main(void);
static void touch_keyboard_clear_all(void);
static void touch_deliver_head(void *timer, void *info);

static int64_t touch_present_now_ns(void) {
#ifdef TOUCH_HOST_TEST
    if (g_test_ops && g_test_ops->present_now_ns) return g_test_ops->present_now_ns();
#endif
    return present_now_ns();
}

/* Only an enrolled recognizer whose wire deadline was reached needs replay.
 * Long holds must also belong to this reader's monotonic clock epoch. */
static double touch_delay_locked(const touch_slot_t *s) {
    uint32_t id = s->pointer_id;
    if (s->action != ISWS_TOUCH_UP || id >= ISWS_MAX_POINTERS || !g_delivery.down[id].press_ticks) return 0;
    int64_t down = g_delivery.down[id].wire_ns;
    if (down <= 0 || s->timestamp_ns <= down) return 0;
    int64_t span = s->timestamp_ns - down;
    double threshold = g_delivery.down[id].press_delay_ns;
    if ((double)span < threshold) return 0;
    if (span > TOUCH_MAX_REPLAY_NS &&
        (!g_reader_start_ns || down < g_reader_start_ns || s->timestamp_ns > touch_present_now_ns())) {
        return 0;
    }
    /* Preserve timer ordering, not the entire queued physical contact. */
    double replay_ns = (double)span;
    if (replay_ns > threshold + 5000000.0) replay_ns = threshold + 5000000.0;
    uint64_t elapsed = touch_mach_abs_time() - g_delivery.down[id].press_ticks;
    double delay = replay_ns / 1e9 - touch_timestamp_seconds(elapsed);
    /* CF clamps an already overdue recognizer's date to now during
     * registration. Keep UP strictly after it, including equal deadlines. */
    if (delay <= 0) return 0.000001;
    return replay_ns == threshold ? delay + 0.000001 : delay;
}

/* Only the FIFO head can arm the timer. */
static void touch_arm_head_locked(void) {
    if (g_delivery.expired_in_nested_loop) return;
    double delay = touch_delay_locked(&g_delivery.slots[g_delivery.head]);
    double now = g_tsyms.CFAbsoluteTimeGetCurrent();
    double date = now + (delay > 0 ? delay : 0);
    if (g_delivery.timer) {
        /* This is the pending head's timer, never the one in its callback. */
        g_tsyms.CFRunLoopTimerSetNextFireDate(g_delivery.timer, date);
        return;
    }
    void *timer = g_tsyms.CFRunLoopTimerCreate(NULL, date, 0.0, 0, 0, touch_deliver_head, NULL);
    if (!timer) {
        touch_log_str("[touch] failed to allocate input timer\n");
        return; /* keep the head; the next enqueue will retry */
    }
    g_delivery.timer = timer;
    g_tsyms.CFRunLoopAddTimer(g_delivery.loop, timer, g_delivery.common_modes);
    g_tsyms.CFRelease(timer); /* CF retains it until the one-shot is invalidated */
}

/* Exclude HID construction and application dispatch before UIKit's Began
 * handoff when matching a recognizer's m_startDate to this contact. */
static void touch_down_handoff(uint32_t id) {
    touch_mutex_lock(&g_delivery.lock);
    if (g_delivery.loop && g_delivery.down[id].wire_ns > 0) {
        g_delivery.down[id].main_ticks = touch_mach_abs_time();
    }
    touch_mutex_unlock(&g_delivery.lock);
}

/* On 23G90 UIDelayedAction.touchWithDelay: records m_startDate before
 * constructing or rearming its NSTimer. Even with an overdue fireDate,
 * the base UIWindow handoff can precede that date by the whole tap.
 * Match the timer's target to the touch being processed by UIWindow. Only
 * a stationary release uses this anchor; MOVE is delivered immediately. */
static void touch_delayed_action(void *action, void *cmd, double delay) {
    g_delayed_action_orig(action, cmd, delay);
#ifndef TOUCH_HOST_TEST
    if (sys0(SYS_gettid) != sys0(SYS_getpid)) return;
#endif
    if (!g_window_down_event || !(delay > 0)) return;
    uint32_t id = g_down_id;
    void *target = touch_ivar(action, "m_target");
    void *lookup = g_tsyms.sel_registerName("_touchesForGestureRecognizer:");
    if (!target || !objc_responds(g_window_down_event, lookup)) return;
    void *set = ((void *(*)(void *, void *, void *))g_tsyms.objc_msgSend)(g_window_down_event, lookup, target);
    if (!touch_set_contains(set, g_direct_touches[id])) return;
    void *date = touch_ivar(action, "m_startDate");
    if (!date || !touch_ivar(action, "m_timer")) return;

    double start = g_tsyms.CFDateGetAbsoluteTime(date);
    uint64_t ticks = touch_mach_abs_time();
    double age = (g_tsyms.CFAbsoluteTimeGetCurrent() - start) * 1e9 / touch_ns_per_tick();
    if (!(age >= 0 && age < (double)ticks)) return;
    uint64_t anchor = ticks - (uint64_t)age;
    touch_mutex_lock(&g_delivery.lock);
    /* When several recognizers enroll, the shortest wait is the first
     * possible transition. A later context-menu timer must not replace it. */
    if (anchor >= g_delivery.down[id].main_ticks &&
        (!g_delivery.down[id].press_ticks || delay * 1e9 < g_delivery.down[id].press_delay_ns)) {
        g_delivery.down[id].press_ticks = anchor;
        g_delivery.down[id].press_delay_ns = delay * 1e9;
        const touch_slot_t *next = &g_delivery.slots[g_delivery.head];
        int64_t down = g_delivery.down[id].wire_ns;
        if (g_delivery.count && next->pointer_id == id && next->action == ISWS_TOUCH_UP && down > 0 &&
            next->timestamp_ns > down && (double)(next->timestamp_ns - down) >= delay * 1e9) {
            /* CF clamps a past fire date to now. Leave a shorter release in
             * its original position ahead of the recognizer's timer. */
            touch_arm_head_locked();
        }
    }
    touch_mutex_unlock(&g_delivery.lock);
}

/* 23G90 __CFRunLoopDoTimer invalidates a zero-interval timer after its
 * callback (0x1835556c4). A repeating timer whose new fire tick isn't
 * strictly later than the saved tick advances by its interval (0x18355571c).
 * Use a distinct one-shot for the next pending deadline. */
static void touch_deliver_head(void *timer, void *info) {
    (void)info;
    touch_mutex_lock(&g_delivery.lock);
    if (!g_delivery.count || timer != g_delivery.timer) {
        touch_mutex_unlock(&g_delivery.lock);
        return;
    }
    g_delivery.timer = NULL;
    if (g_delivery.delivering) {
        /* A nested run loop consumed the one-shot during sendEvent:. The
         * outer callback still owns UIKit's shared event until it returns. */
        g_delivery.expired_in_nested_loop = 1;
        touch_mutex_unlock(&g_delivery.lock);
        return;
    }
    g_delivery.delivering = 1;
    unsigned head = g_delivery.head;
    touch_slot_t batch[TOUCH_MOVE_HISTORY];
    batch[0] = g_delivery.slots[head];
    const uint32_t action = batch[0].action, id = batch[0].pointer_id;
    /* CF may have collected the long-press timer in the same turn as this
     * MOVE. Returning after only a sub-threshold sample lets it fire even
     * though the next physical sample crossed the pan threshold long ago.
     * Take the queued history of this finger. An UP (even if due),
     * another finger, or any input barrier keeps its own turn. */
    unsigned count = 1;
    while (action == ISWS_TOUCH_MOVE && count < g_delivery.count && count < TOUCH_MOVE_HISTORY) {
        const touch_slot_t *next = &g_delivery.slots[(head + count) % (TOUCH_RING_LEN + 1)];
        if (next->action != ISWS_TOUCH_MOVE || next->pointer_id != id ||
            next->pointer_count != batch[0].pointer_count) break;
        batch[count++] = *next;
    }
    g_delivery.head = (head + count) % (TOUCH_RING_LEN + 1);
    g_delivery.count -= count;
    if (action == TOUCH_CANCEL_ALL) {
        for (unsigned i = 0; i < ISWS_MAX_POINTERS; ++i) g_delivery.down[i].wire_ns = 0;
    } else if (action <= ISWS_TOUCH_CANCEL && id < ISWS_MAX_POINTERS) {
        if (action == ISWS_TOUCH_DOWN) {
            g_delivery.down[id].wire_ns = batch[0].timestamp_ns;
            g_delivery.down[id].origin_x = batch[0].norm_x;
            g_delivery.down[id].origin_y = batch[0].norm_y;
            g_delivery.down[id].main_ticks = touch_mach_abs_time();
            g_delivery.down[id].press_ticks = 0;
        } else if (action == ISWS_TOUCH_MOVE) {
            double w, h;
            get_window_size(&w, &h);
            for (unsigned i = 0; i < count; ++i) {
                double dx = (batch[i].norm_x - g_delivery.down[id].origin_x) * w;
                double dy = (batch[i].norm_y - g_delivery.down[id].origin_y) * h;
                if (dx * dx + dy * dy > TOUCH_TAP_SLOP_PT * TOUCH_TAP_SLOP_PT)
                    g_delivery.down[id].press_ticks = 0;
            }
        } else {
            g_delivery.down[id].wire_ns = 0;
        }
    }
    if (g_delivery.count && timer) touch_arm_head_locked();
    touch_mutex_unlock(&g_delivery.lock);
    if (action == TOUCH_KEYBOARD_EVENT) {
        touch_keyboard_on_main();
    } else if (action == TOUCH_CANCEL_ALL) {
        touch_cancel_all_on_main();
    } else {
        for (unsigned i = 0; i < count; i++) touch_inject(&batch[i]);
    }
    touch_mutex_lock(&g_delivery.lock);
    g_delivery.delivering = 0;
    g_delivery.expired_in_nested_loop = 0;
    if (g_delivery.count && g_delivery.loop && !g_delivery.timer) touch_arm_head_locked();
    touch_mutex_unlock(&g_delivery.lock);
}

/* Resolve CF lazily on main: touch_init can run during libSystem startup.
 * GCD only bootstraps the timer; a GCD drain never delivers touch phases. */
static void touch_start_delivery(void *unused) {
    (void)unused;
    void **mode = touch_dlsym("kCFRunLoopCommonModes");
    g_tsyms.CFRunLoopWakeUp = lsk_sign_fn(touch_dlsym("CFRunLoopWakeUp"));
    g_tsyms.CFRunLoopGetMain = lsk_sign_fn(touch_dlsym("CFRunLoopGetMain"));
    g_tsyms.CFAbsoluteTimeGetCurrent = lsk_sign_fn(touch_dlsym("CFAbsoluteTimeGetCurrent"));
    g_tsyms.CFDateGetAbsoluteTime = lsk_sign_fn(touch_dlsym("CFDateGetAbsoluteTime"));
    g_tsyms.CFRunLoopTimerSetNextFireDate = lsk_sign_fn(touch_dlsym("CFRunLoopTimerSetNextFireDate"));
    g_tsyms.CFRunLoopTimerCreate = lsk_sign_fn(touch_dlsym("CFRunLoopTimerCreate"));
    g_tsyms.CFRunLoopAddTimer = lsk_sign_fn(touch_dlsym("CFRunLoopAddTimer"));
    g_tsyms.CFRelease = lsk_sign_fn(touch_dlsym("CFRelease"));
    void *loop = g_tsyms.CFRunLoopGetMain ? g_tsyms.CFRunLoopGetMain() : NULL;
    if (loop && mode && *mode && g_tsyms.CFRunLoopWakeUp && g_tsyms.CFAbsoluteTimeGetCurrent &&
        g_tsyms.CFRunLoopTimerCreate && g_tsyms.CFRunLoopAddTimer &&
        g_tsyms.CFRunLoopTimerSetNextFireDate && g_tsyms.CFRelease) {
        touch_mutex_lock(&g_delivery.lock);
        g_delivery.loop = loop;
        g_delivery.common_modes = *mode;
        g_delivery.starting = 0;
        touch_arm_head_locked();
        touch_mutex_unlock(&g_delivery.lock);
        return;
    }
#ifdef TOUCH_HOST_TEST
    /* Legacy host fixtures model only libdispatch, not CF timer turns. */
    for (;;) {
        touch_mutex_lock(&g_delivery.lock);
        if (!g_delivery.count) break;
        touch_mutex_unlock(&g_delivery.lock);
        touch_deliver_head(NULL, NULL);
    }
#else
    touch_log_str("[touch] main run loop timer unavailable\n");
    touch_mutex_lock(&g_delivery.lock);
    touch_keyboard_clear_all();
    g_delivery.count = 0;
#endif
    g_delivery.starting = 0;
    touch_mutex_unlock(&g_delivery.lock);
}

/* A pan can cross its movement threshold on the second sample. Keep the
 * first two positions for that transition, and the latest moving pair for
 * release velocity (UP often repeats the last XY a few microseconds later).
 * Only compact a contiguous run still pending at the tail. */
static int touch_coalesce_move_locked(const touch_slot_t *slot, unsigned tail) {
    if (slot->action != ISWS_TOUCH_MOVE || g_delivery.count < TOUCH_MOVE_HISTORY) return 0;
    unsigned i = tail;
    for (unsigned j = 0; j < TOUCH_MOVE_HISTORY; j++) {
        i = (i + TOUCH_RING_LEN) % (TOUCH_RING_LEN + 1);
        const touch_slot_t *prior = &g_delivery.slots[i];
        if (prior->action != ISWS_TOUCH_MOVE || prior->pointer_id != slot->pointer_id ||
            prior->pointer_count != slot->pointer_count) return 0;
    }
    unsigned last = (tail + TOUCH_RING_LEN) % (TOUCH_RING_LEN + 1);
    unsigned previous = (last + TOUCH_RING_LEN) % (TOUCH_RING_LEN + 1);
    g_delivery.slots[previous] = g_delivery.slots[last];
    g_delivery.slots[last] = *slot;
    return 1;
}

static int touch_enqueue(const touch_slot_t *slot) {
    int log_drop = 0;
    int rc = 0;
    touch_mutex_lock(&g_delivery.lock);
    unsigned n = g_delivery.count;
    unsigned tail = (g_delivery.head + n) % (TOUCH_RING_LEN + 1);
    if (!touch_coalesce_move_locked(slot, tail)) {
        int tail_is_cancel_all =
            n > 0 &&
            g_delivery.slots[(tail + TOUCH_RING_LEN) % (TOUCH_RING_LEN + 1)].action == TOUCH_CANCEL_ALL;
        if (slot->action == TOUCH_CANCEL_ALL) {
            /* Keep at most one trailing cancel-all barrier so order ahead of it
             * is preserved and duplicate disconnect/focus barriers coalesce. */
            if (tail_is_cancel_all) {
                touch_mutex_unlock(&g_delivery.lock);
                return 0;
            }
            if (n < TOUCH_RING_LEN + 1) {
                g_delivery.slots[tail] = *slot;
                g_delivery.count++;
            } else {
                g_delivery.slots[(tail + TOUCH_RING_LEN) % (TOUCH_RING_LEN + 1)] = *slot;
            }
            goto arm_and_wake;
        }
        if (n >= TOUCH_RING_LEN) {
            /* Evict the oldest expendable MOVE first so DOWN/UP/CANCEL (and
             * keyboard events) are never lost to motion backpressure. Only
             * evict when the spare barrier slot is free (n == TOUCH_RING_LEN)
             * so slot TOUCH_RING_LEN stays reserved for TOUCH_CANCEL_ALL and
             * any trailing barrier keeps its position at the tail. */
            unsigned drop_off = n;
            if (n == TOUCH_RING_LEN) {
                for (unsigned off = 0; off < n; off++) {
                    unsigned at = (g_delivery.head + off) % (TOUCH_RING_LEN + 1);
                    if (g_delivery.slots[at].action == ISWS_TOUCH_MOVE) {
                        drop_off = off;
                        break;
                    }
                }
            }
            if (drop_off < n) {
                if (drop_off == 0) {
                    g_delivery.head = (g_delivery.head + 1) % (TOUCH_RING_LEN + 1);
                } else {
                    for (unsigned off = drop_off; off + 1 < n; off++) {
                        unsigned dst = (g_delivery.head + off) % (TOUCH_RING_LEN + 1);
                        unsigned src = (g_delivery.head + off + 1) % (TOUCH_RING_LEN + 1);
                        g_delivery.slots[dst] = g_delivery.slots[src];
                    }
                }
                g_delivery.count--;
                n = g_delivery.count;
                tail = (g_delivery.head + n) % (TOUCH_RING_LEN + 1);
                uint64_t drops = ++g_drop_ring_full;
                if (g_touch_trace && (drops & 0xffu) == 1) log_drop = 1;
            } else if (slot->action == ISWS_TOUCH_UP || slot->action == ISWS_TOUCH_CANCEL) {
                /* Zero expendable MOVEs: never evict an unrelated finger's
                 * DOWN/UP/CANCEL (which can discard another finger's only UP
                 * and leave a stuck gesture). Place a reserved cancel-all
                 * barrier at the tail unless one is already trailing, so all
                 * earlier queued events drain in order and any remaining live
                 * contacts are cleanly cancelled under overload. */
                if (!tail_is_cancel_all && n == TOUCH_RING_LEN) {
                    touch_slot_t barrier = { .action = TOUCH_CANCEL_ALL };
                    g_delivery.slots[tail] = barrier;
                    g_delivery.count++;
                }
                uint64_t drops = ++g_drop_ring_full;
                if (g_touch_trace && (drops & 0xffu) == 1) log_drop = 1;
                rc = -1;
                goto arm_and_wake;
            } else {
                uint64_t drops = ++g_drop_ring_full;
                touch_mutex_unlock(&g_delivery.lock);
                if (g_touch_trace && (drops & 0xffu) == 1) touch_log_str("[touch] ring full, event dropped\n");
                return -1;
            }
        }
        g_delivery.slots[tail] = *slot;
        g_delivery.count++;
    }
arm_and_wake:;
    int start = !g_delivery.loop && !g_delivery.starting;
    if (start) g_delivery.starting = 1;
    void *wake = NULL;
    if (g_delivery.loop && !g_delivery.timer) {
        touch_arm_head_locked();
        wake = g_delivery.loop;
    }
    touch_mutex_unlock(&g_delivery.lock);
    if (log_drop) touch_log_str("[touch] ring full, event dropped\n");
    if (wake) g_tsyms.CFRunLoopWakeUp(wake);
    if (start) {
#ifdef TOUCH_HOST_TEST
        if (!g_tsyms.dispatch_async_f) {
            touch_start_delivery(NULL);
            return rc;
        }
#endif
        g_tsyms.dispatch_async_f(g_tsyms.dispatch_main_q, NULL, touch_start_delivery);
    }
    return rc;
}

static int enqueue_touch_for_main(const isws_touch_t *t, uint32_t client_w, uint32_t client_h) {
    touch_slot_t slot;
    if (touch_map_coords(t, client_w, client_h, 1, 1, &slot.norm_x, &slot.norm_y, NULL, NULL) != 0 ||
        t->action > ISWS_TOUCH_CANCEL) {
        __atomic_fetch_add(&g_drop_invalid, 1, __ATOMIC_RELAXED);
        return -1;
    }
    slot.action = t->action;
    slot.pointer_id = t->pointer_id;
    slot.pointer_count = t->pointer_count;
    slot.timestamp_ns = t->timestamp_ns;
    return touch_enqueue(&slot);
}

static void touch_cancel_all(void) {
    touch_slot_t barrier = { .action = TOUCH_CANCEL_ALL };
    touch_enqueue(&barrier);
}

/* ------------------------------------------------------------------ */
/* Keyboard handoff to the main run loop (019 lane 06)                */
/* ------------------------------------------------------------------ */

/* Owned FIFO ring for TEXT/KEY events: the reader thread copies each
 * event and its UTF-8 bytes into an owned ring slot and enqueues a
 * marker, so input goes to the responder established by the preceding
 * touch without dropping back-to-back IME bursts (e.g. marked + commit)
 * or borrowing present.c's buffers. Oversize text (over TOUCH_KB_UTF8_MAX
 * bytes) is dropped rather than truncated mid-sequence. */
#define TOUCH_KB_QUEUE_LEN 16u
#define TOUCH_KB_UTF8_MAX  4096u
static volatile int g_kb_lock;
static present_event_t g_kb_slots[TOUCH_KB_QUEUE_LEN];
static uint8_t g_kb_utf8[TOUCH_KB_QUEUE_LEN][TOUCH_KB_UTF8_MAX];
static uint8_t g_kb_deliver_utf8[TOUCH_KB_UTF8_MAX]; /* main thread only */
static uint32_t g_kb_head;
static uint32_t g_kb_count;
static uint32_t g_drop_kb_busy;
static uint32_t g_drop_kb_oversize;

static void touch_keyboard_clear_all(void) {
    touch_lock(&g_kb_lock);
    g_kb_head = 0;
    g_kb_count = 0;
    touch_unlock(&g_kb_lock);
}

static void touch_keyboard_on_main(void) {
    present_event_t local_ev;
    touch_lock(&g_kb_lock);
    if (g_kb_count == 0) {
        touch_unlock(&g_kb_lock);
        return;
    }
    local_ev = g_kb_slots[g_kb_head];
    if (local_ev.kind == PRESENT_EV_TEXT && local_ev.u.text.utf8_len > 0) {
        size_t len = local_ev.u.text.utf8_len;
        if (len > TOUCH_KB_UTF8_MAX) len = TOUCH_KB_UTF8_MAX;
        for (size_t i = 0; i < len; i++) {
            g_kb_deliver_utf8[i] = g_kb_utf8[g_kb_head][i];
        }
        local_ev.u.text.utf8 = g_kb_deliver_utf8;
        local_ev.u.text.utf8_len = len;
    }
    g_kb_head = (g_kb_head + 1u) % TOUCH_KB_QUEUE_LEN;
    g_kb_count--;
    touch_unlock(&g_kb_lock);
    (void)keyboard_handle_event(&local_ev);
}

static int touch_enqueue_keyboard_for_main(const present_event_t *ev) {
    uint32_t idx;
    if (!ev) return -1;
    if (ev->kind == PRESENT_EV_TEXT && ev->u.text.utf8_len > TOUCH_KB_UTF8_MAX) {
        g_drop_kb_oversize++;
        if (g_touch_trace) {
            touch_log_str("[touch] keyboard text dropped (oversize)\n");
        }
        return -1;
    }
    touch_lock(&g_kb_lock);
    if (g_kb_count >= TOUCH_KB_QUEUE_LEN) {
        g_drop_kb_busy++;
        touch_unlock(&g_kb_lock);
        if (g_touch_trace) {
            touch_log_str("[touch] keyboard event dropped (slot busy)\n");
        }
        return -1;
    }
    idx = (g_kb_head + g_kb_count) % TOUCH_KB_QUEUE_LEN;
    g_kb_slots[idx] = *ev;
    if (ev->kind == PRESENT_EV_TEXT) {
        size_t len = ev->u.text.utf8_len;
        if (len > 0 && ev->u.text.utf8) {
            for (size_t i = 0; i < len; i++) {
                g_kb_utf8[idx][i] = ev->u.text.utf8[i];
            }
            g_kb_slots[idx].u.text.utf8 = g_kb_utf8[idx];
        } else {
            g_kb_slots[idx].u.text.utf8 = NULL;
            g_kb_slots[idx].u.text.utf8_len = 0;
        }
    }
    g_kb_count++;
    touch_unlock(&g_kb_lock);

    touch_slot_t marker = { .action = TOUCH_KEYBOARD_EVENT };
    int rc = touch_enqueue(&marker);
    if (rc != 0) {
        touch_lock(&g_kb_lock);
        if (g_kb_count > 0) g_kb_count--;
        touch_unlock(&g_kb_lock);
    }
    return rc;
}

#ifdef TOUCH_HOST_TEST
/* Host-test stubs for keyboard.c: touch_test links touch.c without
 * keyboard.c, so the real symbols are absent. The stubs record
 * calls so touch_test can assert the TEXT/KEY routing; the device
 * build never compiles this branch and links the real keyboard.c. */
static int g_kb_stub_init_calls;
static int g_kb_stub_handle_calls;
static int g_kb_stub_last_kind;
static int g_kb_stub_visible;
static int g_kb_stub_hide_calls;
static char g_kb_stub_last_text[64];
static size_t g_kb_stub_last_text_len;

void keyboard_init(void) { g_kb_stub_init_calls++; }

int keyboard_handle_event(const present_event_t *ev) {
    size_t len;
    size_t i;
    if (!ev) return -1;
    g_kb_stub_handle_calls++;
    g_kb_stub_last_kind = (int)ev->kind;
    if (ev->kind == PRESENT_EV_TEXT) {
        len = ev->u.text.utf8_len;
        if (len > sizeof(g_kb_stub_last_text) - 1) {
            len = sizeof(g_kb_stub_last_text) - 1;
        }
        for (i = 0; i < len; i++) {
            g_kb_stub_last_text[i] = (char)ev->u.text.utf8[i];
        }
        g_kb_stub_last_text[len] = '\0';
        g_kb_stub_last_text_len = ev->u.text.utf8_len;
    }
    return 0;
}

int keyboard_request_show(int show) {
    (void)show;
    g_kb_stub_hide_calls++;
    return 0;
}

int keyboard_is_visible(void) { return g_kb_stub_visible; }

int touch_test_kb_init_calls(void) { return g_kb_stub_init_calls; }
int touch_test_kb_calls(void) { return g_kb_stub_handle_calls; }
int touch_test_kb_last_kind(void) { return g_kb_stub_last_kind; }
int touch_test_kb_hide_calls(void) { return g_kb_stub_hide_calls; }
const char *touch_test_kb_last_text(void) { return g_kb_stub_last_text; }
void touch_test_kb_set_visible(int v) { g_kb_stub_visible = v ? 1 : 0; }
#endif /* TOUCH_HOST_TEST */

/* Handle one event dequeued from the presenter. This is the whole
 * reader-side dispatch, factored out of the reader thread so host
 * tests can drive it without a socket (F7, F8).
 *
 * TOUCH: geometry comes from the latest INFO, exactly as the reader
 * thread used to compute it. The wire timestamp is checked for
 * staleness per pointer: an event more than 1 s older than the last
 * accepted timestamp for that pointer is dropped and counted. A
 * timestamp of 0 means unknown (synthetic events) and is always
 * accepted. IOHIDEvent timestamps use the guest Mach clock anchored at
 * the first DOWN and elapsed wire time within that contact sequence.
 *
 * TEXT / KEY (019 lane 06): routed to keyboard.c on the main run loop
 * via touch_enqueue_keyboard_for_main(). The text bytes are copied
 * out of the borrowed present.c buffer first: the next pump could
 * overwrite that buffer before delivery.
 *
 * FOCUS lost: cancel every active finger (F7) and hide the soft
 * keyboard if one is showing (lane 06 contract item 3). FOCUS
 * gained and INFO: nothing to do here; INFO is already reflected
 * in present_last_info().
 *
 * Returns 0 when the event was accepted (or was a no-op), -1 when it
 * was dropped. */
int touch_handle_present_event(const present_event_t *ev) {
    if (!ev) return -1;
    if (ev->kind == PRESENT_EV_TOUCH) {
        isws_info_t info = present_last_info();
        uint32_t cw = info.client_w ? info.client_w : (present_stride() / 4u);
        uint32_t ch = info.client_h ? info.client_h : present_height();
        uint32_t id = ev->u.touch.pointer_id;
        int64_t ts = ev->u.touch.timestamp_ns;
        int rc;
        if (cw == 0 || ch == 0) return -1;
        if (id < ISWS_MAX_POINTERS && ts != 0 && g_wire_ts_set[id] && ts < g_last_wire_ts[id] &&
            (uint64_t)g_last_wire_ts[id] - (uint64_t)ts > 1000000000ULL) {
            g_drop_stale++;
            if (g_touch_trace) {
                touch_log_str("[touch] stale event dropped\n");
            }
            return -1;
        }
        rc = enqueue_touch_for_main(&ev->u.touch, cw, ch);
        if (rc == 0 && id < ISWS_MAX_POINTERS && ts != 0) {
            g_last_wire_ts[id] = ts;
            g_wire_ts_set[id] = 1;
        }
        return rc;
    }
    if (ev->kind == PRESENT_EV_TEXT || ev->kind == PRESENT_EV_KEY) {
        return touch_enqueue_keyboard_for_main(ev);
    }
    if (ev->kind == PRESENT_EV_FOCUS) {
        if (ev->u.focus.focused == 0) {
            touch_cancel_all();
            if (keyboard_is_visible()) {
                (void)keyboard_request_show(0);
            }
        }
        return 0;
    }
    return 0;
}

#ifndef TOUCH_HOST_TEST
static void *touch_reader_thread(void *arg) {
    (void)arg;
    for (;;) {
        int wr;
        present_event_t ev;

        if (!present_connected()) {
            if (g_reader_was_connected) {
                /* The presenter went away with fingers possibly down:
                 * cancel them so the next session starts clean (F7). */
                touch_cancel_all();
                g_reader_was_connected = 0;
            }
            sleep_ms_raw(TOUCH_POLL_TIMEOUT_MS);
            continue;
        }
        g_reader_was_connected = 1;

        wr = present_wait_readable(TOUCH_POLL_TIMEOUT_MS);
        if (wr < 0) {
            sleep_ms_raw(TOUCH_POLL_TIMEOUT_MS);
            continue;
        }

        if (wr > 0 && present_pump() != 0) {
            sleep_ms_raw(TOUCH_POLL_TIMEOUT_MS);
            continue;
        }

        while (present_poll_event(&ev)) {
            touch_handle_present_event(&ev);
        }
    }
    return NULL;
}
#endif

/* ------------------------------------------------------------------ */
/* Self-test (IOSWINE_TOUCH_SELFTEST=1)                               */
/* ------------------------------------------------------------------ */

static void *touch_selftest_worker(void *arg) {
    (void)arg;
    uint64_t before = touch_get_tab_index();

    double win_w, win_h;
    get_window_size(&win_w, &win_h);
    /* Client pixels, not window points (F6). The tap point is a
     * window point (107, 791); convert it with the latest INFO
     * mapping when one has arrived, and fall back to treating the
     * window size as the client size (the old behaviour) when no INFO
     * has arrived yet. Passing the window size as the client size and
     * the window point as client pixels only gave the right answer by
     * accident. */
    {
        isws_info_t info = present_last_info();
        uint32_t cw = info.client_w ? info.client_w : (uint32_t)(win_w + 0.5);
        uint32_t ch = info.client_h ? info.client_h : (uint32_t)(win_h + 0.5);
        if (cw == 0) cw = (uint32_t)TOUCH_DEFAULT_WIN_W;
        if (ch == 0) ch = (uint32_t)TOUCH_DEFAULT_WIN_H;

        /* Synthesize tap DOWN at window point (107, 791) */
        isws_touch_t down_t;
        down_t.action = ISWS_TOUCH_DOWN;
        down_t.pointer_id = 0;
        down_t.pointer_count = 1;
        down_t.x = (float)(107.0 * (double)cw / win_w);
        down_t.y = (float)(791.0 * (double)ch / win_h);
        down_t.timestamp_ns = 0;
        enqueue_touch_for_main(&down_t, cw, ch);

        sleep_ms_raw(60);

        /* Synthesize tap UP at window point (107, 791) */
        isws_touch_t up_t;
        up_t.action = ISWS_TOUCH_UP;
        up_t.pointer_id = 0;
        up_t.pointer_count = 1;
        up_t.x = (float)(107.0 * (double)cw / win_w);
        up_t.y = (float)(791.0 * (double)ch / win_h);
        up_t.timestamp_ns = 0;
        enqueue_touch_for_main(&up_t, cw, ch);
    }

    /* Poll for tab index update (1 s total; the default route is
     * synchronous on the main queue, so the tap is delivered before
     * this poll starts, but keep the full second: a fallback to route
     * C or a slow main queue must not flake the verdict). */
    uint64_t after = before;
    for (int iter = 0; iter < 20; iter++) {
        sleep_ms_raw(50);
        after = touch_get_tab_index();
        if (after != before) break;
    }

    char buf[64];
    size_t pos = 0;
    const char *p1 = "[touch] selftest tab before=";
    for (size_t i = 0; p1[i]; i++) buf[pos++] = p1[i];
    pos += fmt_u64(buf + pos, before);
    const char *p2 = " after=";
    for (size_t i = 0; p2[i]; i++) buf[pos++] = p2[i];
    pos += fmt_u64(buf + pos, after);
    buf[pos++] = '\n';
    touch_log_write(buf, pos);

    /* End-to-end delivery count, on its own line so the tab line above
     * stays byte-identical (F11). Pass on device is after=1 AND
     * sendevent>=1: the tab switch proves the app reacted, the count
     * proves the tap reached -[UIApplication sendEvent:] at all. When
     * the count is 0 but the tab still switched, the delivery went
     * through a path the hook does not see; when the count is >=1 but
     * after stays 0, the event reached sendEvent: and died downstream
     * (hit-testing, gesture environment: lane 02's territory). */
    {
        char sbuf[64];
        size_t spos = 0;
        const char *sp = "[touch] selftest sendevent=";
        for (size_t i = 0; sp[i]; i++) sbuf[spos++] = sp[i];
        spos += fmt_u64(sbuf + spos, g_sendevent_count);
        sbuf[spos++] = '\n';
        touch_log_write(sbuf, spos);
    }

    return NULL;
}

void touch_on_frame(uint64_t frame_no) {
    /* snapshot.c calls this on main, after restoring any temporary layer
     * masks and logging the present result. Sample existing frames only. */
    if (g_touch_trace) g_trace_frame = frame_no;
    if (g_touch_trace && g_tsyms.objc_loadWeak) {
        for (unsigned i = 0; i < ISWS_MAX_POINTERS; i++) {
            unsigned left = g_switch_trace[i].frames_left;
            if (!left) continue;
            g_switch_trace[i].frames_left--;
            if (left == 10 || left == 1)
                touch_trace_switch_state(g_tsyms.objc_loadWeak(&g_switch_trace[i].weak),
                                         "after-frame", frame_no, NULL, NULL);
        }
    }
    if (!g_touch_selftest) return;
    if (frame_no != 20) return;
    if (__atomic_exchange_n(&g_selftest_done, 1, __ATOMIC_ACQ_REL) != 0) {
        return;
    }
    ensure_dispatch_syms();
    if (g_tsyms.pthread_create) {
        uint64_t th = 0;
        g_tsyms.pthread_create(&th, NULL, touch_selftest_worker, NULL);
    } else {
        touch_selftest_worker(NULL);
    }
}

void touch_init(void) {
    const char *en = touch_getenv("IOSWINE_TOUCH");
    const char *st = touch_getenv("IOSWINE_TOUCH_SELFTEST");
    int enabled = (en && en[0] == '1' && en[1] == '\0') ||
                  (st && st[0] == '1' && st[1] == '\0');
    if (!enabled) {
        return;
    }

    const char *tr = touch_getenv("IOSWINE_TOUCH_TRACE");
    g_touch_trace = (tr && tr[0] == '1' && tr[1] == '\0');
    g_touch_selftest = (st && st[0] == '1' && st[1] == '\0');

    /* Route selection. Default is route D (020, the 052 combined
     * path: Internal + signal + drain + processEventQueue + sendEvent
     * fallback). IOSWINE_TOUCH_DIRECT=1 selects route C (UITouchesEvent
     * fallback); IOSWINE_TOUCH_QUEUE=1 selects route A (the old
     * wrapper default, kept only for A/B); IOSWINE_TOUCH_INTERNAL=1
     * selects route D as well (the old route B name is an alias).
     * DIRECT wins if several are set, then QUEUE, then INTERNAL. */
    const char *di = touch_getenv("IOSWINE_TOUCH_DIRECT");
    const char *qu = touch_getenv("IOSWINE_TOUCH_QUEUE");
    const char *in = touch_getenv("IOSWINE_TOUCH_INTERNAL");
    g_touch_direct = (di && di[0] == '1' && di[1] == '\0');
    g_touch_queue = (!g_touch_direct) && (qu && qu[0] == '1' && qu[1] == '\0');
    g_touch_internal = (!g_touch_direct && !g_touch_queue) &&
                       (in && in[0] == '1' && in[1] == '\0');

    /* Sender ID override (finding 3): "magic", "0", hex, or decimal. */
    const char *sid = touch_getenv("IOSWINE_TOUCH_SENDER_ID");
    g_sender_override = 0;
    g_sender_override_value = 0;
    if (sid && sid[0] != '\0') {
        uint64_t parsed = 0;
        if (touch_parse_u64(sid, &parsed) == 0) {
            g_sender_override = 1;
            g_sender_override_value = parsed;
        } else if (g_touch_trace) {
            touch_log_str("[touch] bad IOSWINE_TOUCH_SENDER_ID, ignored\n");
        }
    }

    /* Context-id override (020 lane 02): forces the context id stamped
     * on the HID event. Must fit in 32 bits; anything else is ignored. */
    const char *cid = touch_getenv("IOSWINE_TOUCH_CTX_ID");
    g_ctx_override = 0;
    g_ctx_override_value = 0;
    if (cid && cid[0] != '\0') {
        uint64_t parsed = 0;
        if (touch_parse_u64(cid, &parsed) == 0 && parsed <= 0xFFFFFFFFu) {
            g_ctx_override = 1;
            g_ctx_override_value = parsed;
        } else if (g_touch_trace) {
            touch_log_str("[touch] bad IOSWINE_TOUCH_CTX_ID, ignored\n");
        }
    }

    /* Guessed 0xb0005 context-id field (020 lane 02): off by default,
     * only written when IOSWINE_TOUCH_CTX_FIELD=1. */
    const char *cf = touch_getenv("IOSWINE_TOUCH_CTX_FIELD");
    g_ctx_field = (cf && cf[0] == '1' && cf[1] == '\0');

    /* 021 lane 04: the interim TouchUpInside hack. Off by default:
     * real UIControl tracking fires the action itself, and the hack
     * would double-fire. Set IOSWINE_TOUCH_TAP_HACK=1 only if a
     * device run shows tracking still does not complete. */
    const char *th = touch_getenv("IOSWINE_TOUCH_TAP_HACK");
    g_touch_tap_hack = (th && th[0] == '1' && th[1] == '\0');

    if (g_started) return;
    g_started = 1;
    g_reader_start_ns = touch_present_now_ns();

    if (ensure_dispatch_syms() != 0) {
        touch_log_str("[touch] init failed: missing libdispatch/pthread symbols\n");
        return;
    }

#ifndef TOUCH_HOST_TEST
    {
        uint64_t th = 0;
        if (g_tsyms.pthread_create(&th, NULL, touch_reader_thread, NULL) == 0) {
            touch_log_str("[touch] reader started\n");
        } else {
            touch_log_str("[touch] init failed: pthread_create failed\n");
        }
    }
#else
    touch_log_str("[touch] reader started\n");
#endif

    /* Keyboard subsystem (019 lane 06): no-op unless
     * IOSWINE_KEYBOARD=1. Started here because the reader thread
     * above is what feeds it TEXT/KEY events. */
    keyboard_init();
}

/* ------------------------------------------------------------------ */
/* Host test helpers                                                  */
/* ------------------------------------------------------------------ */

#ifdef TOUCH_HOST_TEST
void touch_test_configure(const touch_test_ops_t *ops) {
    g_test_ops = ops;
    if (ops) {
        if (ops->receive_internal_fn) {
            g_tsyms.receive_internal = ops->receive_internal_fn;
        }
        if (ops->drain_events_fn) {
            g_tsyms.drain_events = ops->drain_events_fn;
        }
        if (ops->process_event_queue_fn) {
            g_tsyms.process_event_queue = ops->process_event_queue_fn;
        }
    }
}

void touch_test_reset(void) {
    /* Clear the test ops first: touch_test_configure stores a pointer
     * to the caller's stack-local ops struct, so a stale pointer here
     * is a use-after-scope read the next time touch_getenv runs
     * (ASan catches it when the stack layout shifts). Every test
     * calls touch_test_configure after reset, so nothing depends on
     * the old pointer surviving. */
    g_test_ops = NULL;
    touch_tap_reset(NULL);
    touch_memset(&g_tsyms, 0, sizeof(g_tsyms));
    touch_memset(&g_delivery, 0, sizeof(g_delivery));
    touch_memset(&g_event_clock, 0, sizeof(g_event_clock));
    touch_memset(g_fingers, 0, sizeof(g_fingers));
    g_started = 0;
    g_reader_start_ns = 0;
    g_logged_missing_fetcher = 0;
    g_logged_missing_syms = 0;
    g_touch_trace = 0;
    g_touch_selftest = 0;
    g_touch_direct = 0;
    g_touch_tap_hack = 0;
    g_touch_internal = 0;
    g_touch_queue = 0;
    g_sender_override = 0;
    g_sender_override_value = 0;
    g_ctx_override = 0;
    g_ctx_override_value = 0;
    g_ctx_field = 0;
    g_ctx_logged = 0;
    g_ctx_last_logged = 0;
    g_sendevent_hooked = 0;
    g_pipeline_hooks_installed = 0;
    g_selftest_done = 0;
    g_sendEvent_orig = NULL;
    g_sendevent_count = 0;
    g_move_log_n = 0;
    g_drop_ring_full = 0;
    g_drop_invalid = 0;
    g_drop_stale = 0;
    g_cancel_all_sent = 0;
    touch_memset(g_last_wire_ts, 0, sizeof(g_last_wire_ts));
    touch_memset(g_wire_ts_set, 0, sizeof(g_wire_ts_set));
    g_reader_was_connected = 0;
    g_drain_orig = NULL;
    g_dispatcher_received_orig = NULL;
    g_window_sendEvent_orig = NULL;
    g_delayed_action_orig = NULL;
    g_window_down_event = NULL;
    g_app_action_orig = NULL;
    g_press_elapsed_orig = NULL;
    touch_memset(g_switch_trace, 0, sizeof(g_switch_trace));
    g_trace_frame = 0;
    touch_memset(g_direct_touches, 0, sizeof(g_direct_touches));
    touch_memset(g_direct_prev_x, 0, sizeof(g_direct_prev_x));
    touch_memset(g_direct_prev_y, 0, sizeof(g_direct_prev_y));
    g_direct_touch_count = 0;
    g_kb_lock = 0;
    g_kb_head = 0;
    g_kb_count = 0;
    g_drop_kb_busy = 0;
    g_drop_kb_oversize = 0;
    g_kb_stub_init_calls = 0;
    g_kb_stub_handle_calls = 0;
    g_kb_stub_last_kind = 0;
    g_kb_stub_visible = 0;
    g_kb_stub_hide_calls = 0;
    g_kb_stub_last_text[0] = '\0';
    g_kb_stub_last_text_len = 0;
    touch_lock(&g_win_lock);
    g_win_size_set = 0;
    g_win_w = 0.0;
    g_win_h = 0.0;
    touch_unlock(&g_win_lock);
}

uint64_t touch_test_sendevent_count(void) {
    return g_sendevent_count;
}

void touch_test_drop_counts(uint64_t *ring_full, uint64_t *invalid,
                            uint64_t *stale, uint64_t *cancel_all) {
    if (ring_full) *ring_full = g_drop_ring_full;
    if (invalid) *invalid = g_drop_invalid;
    if (stale) *stale = g_drop_stale;
    if (cancel_all) *cancel_all = g_cancel_all_sent;
}

int touch_test_process_touch(const isws_touch_t *t, uint32_t client_w, uint32_t client_h) {
    return enqueue_touch_for_main(t, client_w, client_h);
}

uint32_t touch_test_fingers_down(void) {
    uint32_t n = 0;
    for (uint32_t i = 0; i < ISWS_MAX_POINTERS; i++) {
        if (g_fingers[i].active) n++;
    }
    return n;
}
#endif
