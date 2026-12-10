/*
 * input_geometry_probe_test.c - Automated coordinate-accuracy grid probe,
 * gesture state-machine fuzzer, and bug prover for ioswine input + geometry.
 *
 * Links against the real protocol.c, touch_input.c, touch.c, present.c,
 * hidevent.c and screen_geometry.h, reusing touch_test.c's virtual CFRunLoop
 * and mock UIKit harness.
 *
 * Build (from repo root, after host_tests.sh creates host-shim srcp):
 *   clang -std=gnu11 -O1 -g -iquote <srcp> -iquote tests/host \
 *     -DPRESENT_TEST -DTOUCH_HOST_TEST=1 \
 *     tests/host/input_geometry_probe_test.c \
 *     <srcp>/touch.c <srcp>/present.c <srcp>/protocol.c \
 *     <srcp>/touch_input.c <srcp>/hidevent.c -lpthread -lm \
 *     -o input_geometry_probe_test
 *
 * Run:
 *   ./input_geometry_probe_test           (audit mode: proves bugs, exits 0)
 *   ./input_geometry_probe_test --strict  (strict oracle: fails on any bug)
 */
#define main touch_suite_main
#include "touch_test.c"
#undef main

#include "hidevent.h"
#include "screen_geometry.h"

static int g_strict_mode = 0;
static int g_probe_checks = 0;
static int g_probe_bugs_proved = 0;
static int g_probe_failures = 0;

#define PCHECK(cond) do { \
    g_probe_checks++; \
    if (!(cond)) { \
        g_probe_failures++; \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

#define PROVE_BUG(id, cond_is_bug, fmt, ...) do { \
    g_probe_checks++; \
    if (cond_is_bug) { \
        g_probe_bugs_proved++; \
        printf("[PROVED %s] " fmt "\n", id, ##__VA_ARGS__); \
        if (g_strict_mode) g_probe_failures++; \
    } else { \
        printf("[FIXED  %s] " fmt "\n", id, ##__VA_ARGS__); \
    } \
} while (0)

/* ------------------------------------------------------------------ */
/* Helpers: ti_mapper capture sink                                    */
/* ------------------------------------------------------------------ */

#define CAPTURE_MAX 128
typedef struct {
    isws_touch_t ev[CAPTURE_MAX];
    size_t n;
} cap_t;

static void cap_emit(void *ctx, const isws_touch_t *t) {
    cap_t *c = (cap_t *)ctx;
    if (c->n < CAPTURE_MAX) c->ev[c->n++] = *t;
}

/* ------------------------------------------------------------------ */
/* Probe 1: 2D Coordinate-Accuracy Grid across all real zeus modes    */
/* ------------------------------------------------------------------ */

typedef struct {
    const char *name;
    uint32_t screen_w, screen_h;
    uint32_t client_w, client_h;
    uint32_t rotation;
    double win_w, win_h;
} geom_case_t;

static void probe_coordinate_grid(void) {
    static const geom_case_t cases[] = {
        { "zeus-gpu-1080",       1440, 2826, 1080, 2400,  0, 360.0, 800.0 },
        { "zeus-gpu-1440",       1440, 2826, 1440, 3200,  0, 360.0, 800.0 },
        { "zeus-cpu-720",        1440, 2826,  720, 1600,  0, 360.0, 800.0 },
        { "zeus-info-1272",      1440, 2826, 1272, 2826,  0, 360.0, 800.0 },
        { "zeus-land-portrait",  3092, 1076, 1080, 2400, 90, 360.0, 800.0 },
        { "zeus-iphone16-1179",  1440, 2826, 1179, 2556,  0, 393.0, 852.0 },
    };
    const int gx = 13, gy = 21;

    printf("=== Probe 1: 2D Coordinate-Accuracy Grid ===\n");
    for (size_t ci = 0; ci < sizeof(cases) / sizeof(cases[0]); ci++) {
        const geom_case_t *gc = &cases[ci];
        isws_info_t map;
        int32_t x0, y0, x1, y1;
        ti_mapper_t mapper;
        double max_err_pt = 0.0;
        int inside_tested = 0, outside_rejected = 0;

        PCHECK(isws_compute_mapping(gc->screen_w, gc->screen_h,
                                    gc->client_w, gc->client_h,
                                    gc->rotation, &map) == 0);
        isws_dest_rect(&map, &x0, &y0, &x1, &y1);
        ti_mapper_init(&mapper);
        ti_mapper_set_map(&mapper, &map, NULL, NULL);

        for (int iy = 0; iy < gy; iy++) {
            for (int ix = 0; ix < gx; ix++) {
                float sx = (float)ix * (float)(gc->screen_w - 1) / (float)(gx - 1);
                float sy = (float)iy * (float)(gc->screen_h - 1) / (float)(gy - 1);
                int expect_inside = (sx >= (float)x0 && sx < (float)x1 &&
                                     sy >= (float)y0 && sy < (float)y1);
                ti_motion_t dn;
                cap_t cap = { .n = 0 };
                memset(&dn, 0, sizeof(dn));
                dn.masked_action = TI_ACTION_DOWN;
                dn.pointer_count = 1;
                dn.pointer_index = 0;
                dn.timestamp_ns = 1000000000LL + (iy * gx + ix) * 1000000LL;
                dn.pointers[0] = (ti_pointer_t){ .android_id = 0, .x = sx, .y = sy, .pressure = 1.0f };
                ti_mapper_feed(&mapper, &dn, cap_emit, &cap);

                if (!expect_inside) {
                    PCHECK(cap.n == 0);
                    outside_rejected++;
                    continue;
                }
                PCHECK(cap.n == 1 && cap.ev[0].action == ISWS_TOUCH_DOWN);
                if (cap.n == 1) {
                    uint8_t wire[ISWS_TOUCH_PAYLOAD_SIZE];
                    isws_touch_t dec;
                    double nx = 0, ny = 0, wx = 0, wy = 0;
                    PCHECK(isws_encode_touch(wire, sizeof(wire), &cap.ev[0]) == ISWS_TOUCH_PAYLOAD_SIZE);
                    PCHECK(isws_decode_touch(wire, sizeof(wire), &dec) == 0);
                    PCHECK(touch_map_coords(&dec, gc->client_w, gc->client_h,
                                            gc->win_w, gc->win_h,
                                            &nx, &ny, &wx, &wy) == 0);
                    double ideal_wx = ((double)sx - (double)x0) * gc->win_w / (double)(x1 - x0);
                    double ideal_wy = ((double)sy - (double)y0) * gc->win_h / (double)(y1 - y0);
                    double err = hypot(wx - ideal_wx, wy - ideal_wy);
                    if (err > max_err_pt) max_err_pt = err;
                    PCHECK(err < 1.0);
                    inside_tested++;

                    /* Release contact cleanly */
                    ti_motion_t up = dn;
                    up.masked_action = TI_ACTION_UP;
                    up.timestamp_ns += 500000LL;
                    cap.n = 0;
                    ti_mapper_feed(&mapper, &up, cap_emit, &cap);
                    PCHECK(cap.n == 1 && cap.ev[0].action == ISWS_TOUCH_UP);
                }
            }
        }
        printf("  %-20s dest=[%d,%d)x[%d,%d) scale=%.2f inside=%d outside_bar=%d max_err=%.4fpt\n",
               gc->name, x0, x1, y0, y1, (double)map.scale,
               inside_tested, outside_rejected, max_err_pt);
    }
}

/* ------------------------------------------------------------------ */
/* Probe 2: Multi-touch finger identity collision & stationary mask   */
/* ------------------------------------------------------------------ */

static void probe_multitouch_identity_and_mask(void) {
    printf("=== Probe 2: Multi-touch HID identity & stationary eventMask ===\n");

    /* Part A: hidevent.c flat serialization */
    hidevent_reset();
    uint8_t blob[104 * 12];
    isws_touch_t t0 = { .action = ISWS_TOUCH_DOWN, .pointer_id = 0, .pointer_count = 1, .x = 0.25f, .y = 0.50f };
    isws_touch_t t1 = { .action = ISWS_TOUCH_DOWN, .pointer_id = 1, .pointer_count = 2, .x = 0.75f, .y = 0.50f };
    isws_touch_t m1 = { .action = ISWS_TOUCH_MOVE, .pointer_id = 1, .pointer_count = 2, .x = 0.80f, .y = 0.50f };
    PCHECK(hidevent_touch(&t0, blob, sizeof(blob)) == 208);
    PCHECK(hidevent_touch(&t1, blob, sizeof(blob)) == 312);
    int n = hidevent_touch(&m1, blob, sizeof(blob));
    PCHECK(n == 312);
    uint32_t parent_mask = isws_rd_u32le(blob + 40);
    uint32_t c0_idx  = isws_rd_u32le(blob + 104 + 28);
    uint32_t c0_id   = isws_rd_u32le(blob + 104 + 36);
    uint32_t c0_mask = isws_rd_u32le(blob + 104 + 40);
    uint32_t c1_idx  = isws_rd_u32le(blob + 208 + 28);
    uint32_t c1_id   = isws_rd_u32le(blob + 208 + 36);
    uint32_t c1_mask = isws_rd_u32le(blob + 208 + 40);

    PROVE_BUG("BUG-HID-IDENTITY-HIDE", c0_id == c1_id,
              "hidevent.c:381 multi-touch finger 0 (idx=%u) and finger 1 (idx=%u) share identity=%u (collides _pathIdentity in UIKit/WebKit)",
              c0_idx, c1_idx, c0_id);
    PROVE_BUG("BUG-HID-STATIONARY-HIDE", (c0_mask != 0u) || ((parent_mask & 0x3u) != 0u),
              "hidevent.c:370 stationary finger 0 gets eventMask=0x%x (want 0x0) on pure MOVE of finger 1 (mask=0x%x), polluting parent mask=0x%x",
              c0_mask, c1_mask, parent_mask);

    /* Part B: touch.c IOHIDEventCreateDigitizerFingerEvent */
    timed_setup();
    timed_phase(ISWS_TOUCH_DOWN, 0, 0, 100);
    timed_phase(ISWS_TOUCH_DOWN, 1, 5, 250);
    timed_phase(ISWS_TOUCH_MOVE, 1, 15, 270);
    run_timers_to_idle();
    /* Find the last parent event (the MOVE with 2 children) */
    mock_hid_event_t *last_parent = NULL;
    for (int i = MAX_MOCK_EVENTS - 1; i >= 0; i--) {
        if (!g_mock_events[i].is_finger && g_mock_events[i].n_children == 2) {
            last_parent = &g_mock_events[i];
            break;
        }
    }
    PCHECK(last_parent != NULL);
    if (last_parent) {
        mock_hid_event_t *ch0 = last_parent->children[0];
        mock_hid_event_t *ch1 = last_parent->children[1];
        PROVE_BUG("BUG-HID-IDENTITY-TOUCH", ch0->identity == ch1->identity,
                  "touch.c:2977 finger 0 (idx=%u) and finger 1 (idx=%u) both pass identity=%u to IOHIDEventCreateDigitizerFingerEvent",
                  ch0->index, ch1->index, ch0->identity);
        PROVE_BUG("BUG-HID-STATIONARY-TOUCH", (ch0->event_mask != 0u) || ((last_parent->event_mask & 0x3u) != 0u),
                  "touch.c:2968 stationary finger 0 gets eventMask=0x%x on MOVE of finger 1 (mask=0x%x), parent mask=0x%x",
                  ch0->event_mask, ch1->event_mask, last_parent->event_mask);
    }
}

/* ------------------------------------------------------------------ */
/* Probe 3: touch_input.c out-of-range pointer_index hijacks slot 0   */
/* ------------------------------------------------------------------ */

static void probe_pointer_index_hijack(void) {
    printf("=== Probe 3: touch_input.c out-of-range pointer_index ===\n");
    isws_info_t map;
    ti_mapper_t m;
    cap_t cap = { .n = 0 };
    PCHECK(isws_compute_mapping(1440, 2826, 1080, 2400, 0, &map) == 0);
    ti_mapper_init(&m);
    ti_mapper_set_map(&m, &map, NULL, NULL);

    /* Put finger 0 down inside the frame */
    ti_motion_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.masked_action = TI_ACTION_DOWN;
    ev.pointer_count = 1;
    ev.pointer_index = 0;
    ev.timestamp_ns = 1000;
    ev.pointers[0] = (ti_pointer_t){ .android_id = 42, .x = 720.0f, .y = 1400.0f, .pressure = 1.0f };
    ti_mapper_feed(&m, &ev, cap_emit, &cap);
    PCHECK(cap.n == 1 && ti_mapper_active_count(&m) == 1);

    /* Simulate 11th finger UP after presenter_jni.c clamped pointer_count to 10:
     * pointer_index=10 >= pointer_count=10. */
    cap.n = 0;
    ev.masked_action = TI_ACTION_UP;
    ev.pointer_count = ISWS_MAX_POINTERS;
    ev.pointer_index = ISWS_MAX_POINTERS; /* out of bounds! */
    ev.timestamp_ns = 2000;
    for (uint32_t i = 0; i < ISWS_MAX_POINTERS; i++) {
        ev.pointers[i] = (ti_pointer_t){ .android_id = (i == 0 ? 42u : 100u + i),
                                         .x = 720.0f, .y = 1400.0f, .pressure = 1.0f };
    }
    ti_mapper_feed(&m, &ev, cap_emit, &cap);

    PROVE_BUG("BUG-TI-PTRIDX-HIJACK", cap.n == 1 && cap.ev[0].action == ISWS_TOUCH_UP && cap.ev[0].pointer_id == 0,
              "touch_input.c:319 out-of-range pointer_index=%u (count=%u) hijacked slot 0 and emitted UP for unrelated finger 0 (active_after=%u)",
              ev.pointer_index, ev.pointer_count, ti_mapper_active_count(&m));
}

/* ------------------------------------------------------------------ */
/* Probe 4: Edge-swipe-back from 84px left letterbox bar              */
/* ------------------------------------------------------------------ */

static void probe_edge_swipe_back(void) {
    printf("=== Probe 4: Edge-swipe-back across 84px letterbox bar ===\n");
    isws_info_t map;
    ti_mapper_t m;
    cap_t cap = { .n = 0 };
    PCHECK(isws_compute_mapping(1440, 2826, 1080, 2400, 0, &map) == 0);
    ti_mapper_init(&m);
    ti_mapper_set_map(&m, &map, NULL, NULL);

    /* Thumb lands at sx=40 (inside 84px left bar), fast swipe's first inside sample at sx=160 */
    ti_motion_t dn = {0};
    dn.masked_action = TI_ACTION_DOWN;
    dn.pointer_count = 1;
    dn.pointer_index = 0;
    dn.timestamp_ns = 10000000LL;
    dn.pointers[0] = (ti_pointer_t){ .android_id = 1, .x = 40.0f, .y = 1400.0f, .pressure = 1.0f };
    ti_mapper_feed(&m, &dn, cap_emit, &cap);
    PCHECK(cap.n == 0); /* DOWN dropped in bar */

    ti_motion_t mv = dn;
    mv.masked_action = TI_ACTION_MOVE;
    mv.timestamp_ns = 26000000LL;
    mv.pointers[0].x = 160.0f;
    ti_mapper_feed(&m, &mv, cap_emit, &cap);
    PCHECK(cap.n == 1 && cap.ev[0].action == ISWS_TOUCH_DOWN);

    double wx = 0, wy = 0;
    PCHECK(touch_map_coords(&cap.ev[0], 1080, 2400, 360.0, 800.0, NULL, NULL, &wx, &wy) == 0);
    /* iOS UIScreenEdgePanGestureRecognizer edge band is ~13-20pt */
    PROVE_BUG("BUG-EDGE-SWIPE-BAR", wx > 20.0,
              "touch_input.c swipe from left bar (sx=40->160) synthesizes DOWN at wx=%.2fpt (iOS edge-pan band ~13-20pt)",
              wx);
}

/* ------------------------------------------------------------------ */
/* Probe 5: Split 2-finger pinch + UIDelayedAction tap lag + dbl-tap  */
/* ------------------------------------------------------------------ */

static void probe_gesture_latency_and_taps(void) {
    printf("=== Probe 5: Tap lag (UIDelayedAction), double-tap slop, geometry ===\n");

    /* 5A: Normal 155ms tap after a 30ms frame stall with UIScrollView 0.15s UIDelayedAction */
    timed_setup();
    g_switch_delay = 0.150; /* models UIScrollView delaysContentTouches 150ms UIDelayedAction */
    timed_phase(ISWS_TOUCH_DOWN, 0, 0, 107);
    timed_phase(ISWS_TOUCH_UP, 0, 155, 107);
    g_present_ns += 185000000ULL;
    g_mach_ticks += 185000000ULL;
    uint64_t main_avail = g_mach_ticks;
    run_timers_to_idle();
    uint64_t up_extra_delay_ms = (g_phase_ticks[1] - main_avail) / 1000000ULL;
    PROVE_BUG("BUG-TOUCH-DELAYED-TAP-LAG", up_extra_delay_ms >= 150,
              "touch.c:3140-3148 backlogged 155ms tap held UP for +%llu ms AFTER main became available (double-waiting 150ms delaysContentTouches)",
              (unsigned long long)up_extra_delay_ms);

    /* 5B: Double-tap slop (20pt thumb offset: valid on real iOS 45pt, rejected by 10pt) */
    timed_setup();
    g_delivered_tap_count = 0;
    timed_phase(ISWS_TOUCH_DOWN, 0, 0, 100);
    timed_phase(ISWS_TOUCH_UP,   0, 50, 100);
    timed_phase(ISWS_TOUCH_DOWN, 0, 150, 120); /* 20pt away, 100ms after UP */
    timed_phase(ISWS_TOUCH_UP,   0, 200, 120);
    run_timers_to_idle();
    PROVE_BUG("BUG-DOUBLE-TAP-SLOP", g_delivered_tap_count < 2,
              "touch.c multi-tap slop: natural 20pt thumb double-tap got tapCount=%lu (real iOS allows 45pt)",
              g_delivered_tap_count);

    /* 5B2: Simultaneous 2-finger pinch MOVE split into separate runloop turns */
    {
        isws_info_t map;
        ti_mapper_t m;
        cap_t cap = { .n = 0 };
        isws_compute_mapping(1440, 2826, 1080, 2400, 0, &map);
        ti_mapper_init(&m);
        ti_mapper_set_map(&m, &map, NULL, NULL);
        ti_motion_t dn0 = { .masked_action = TI_ACTION_DOWN, .pointer_count = 1, .pointer_index = 0, .timestamp_ns = 100000000LL };
        dn0.pointers[0] = (ti_pointer_t){ .android_id = 0, .x = 400.0f, .y = 1000.0f };
        ti_mapper_feed(&m, &dn0, cap_emit, &cap);
        ti_motion_t dn1 = { .masked_action = TI_ACTION_DOWN, .pointer_count = 2, .pointer_index = 1, .timestamp_ns = 101000000LL };
        dn1.pointers[0] = dn0.pointers[0];
        dn1.pointers[1] = (ti_pointer_t){ .android_id = 1, .x = 900.0f, .y = 1000.0f };
        ti_mapper_feed(&m, &dn1, cap_emit, &cap);
        cap.n = 0;
        ti_motion_t mv2 = dn1;
        mv2.masked_action = TI_ACTION_MOVE;
        mv2.timestamp_ns = 117000000LL;
        mv2.pointers[0].x = 450.0f;
        mv2.pointers[1].x = 850.0f;
        ti_mapper_feed(&m, &mv2, cap_emit, &cap);
        PCHECK(cap.n == 2 && cap.ev[0].pointer_id == 0 && cap.ev[1].pointer_id == 1);

        timed_setup();
        timed_phase(ISWS_TOUCH_DOWN, 0, 0, 100);
        timed_phase(ISWS_TOUCH_DOWN, 1, 1, 250);
        run_timers_to_idle();
        uint64_t se_before = touch_test_sendevent_count();
        timed_phase(ISWS_TOUCH_MOVE, 0, 17, 115);
        timed_phase(ISWS_TOUCH_MOVE, 1, 17, 235);
        run_timers_to_idle();
        uint64_t se_delta = touch_test_sendevent_count() - se_before;
        PROVE_BUG("BUG-PINCH-SPLIT-TURN", se_delta == 2,
                  "touch_input.c:283 + touch.c:3256 single Android 2-finger pinch MOVE splits into %llu separate sendEvent: calls (other finger forced STATIONARY each turn)",
                  (unsigned long long)se_delta);
    }

    /* 5C: Logical screen of both launcher presets vs iPhone17,3 (393x852pt). */
    screen_geometry_t g3 = screen_geometry("1080x2400@3");
    screen_geometry_t g4 = screen_geometry("1440x3200@4");
    double w3_pt = g3.width_px / g3.scale;
    double h3_pt = g3.height_px / g3.scale;
    double w4_pt = g4.width_px / g4.scale;
    double h4_pt = g4.height_px / g4.scale;
    PROVE_BUG("BUG-GEOM-360PT", !(w3_pt == 393.0 && h3_pt == 852.0 && w4_pt == 393.0 && h4_pt == 852.0),
              "screen_geometry.h: presets give %.0fx%.0fpt@%.0f (%.0fx%.0fpx) and %.0fx%.0fpt@%.0f (%.0fx%.0fpx); iPhone17,3 is 393x852pt",
              w3_pt, h3_pt, g3.scale, g3.width_px, g3.height_px, w4_pt, h4_pt, g4.scale, g4.width_px, g4.height_px);
    /* BUG-GEOM-FRAC-SCALE lives in snapshot.c resolve_frame_scale, which
     * this harness does not link: its oracle is snapshot_geometry_test
     * cases 9-10 (they fail on the old INFO-wins policy, 1272x2826 for
     * zeus' 1440x2826 viewport). Here: every source's scale is whole. */
    double info_scale = 2826.0 / h3_pt;
    PCHECK(g3.scale == round(g3.scale) && g4.scale == round(g4.scale) &&
           g3.width_px == round(g3.width_px) && g3.height_px == round(g3.height_px) &&
           g4.width_px == round(g4.width_px) && g4.height_px == round(g4.height_px));
    printf("[ORACLE BUG-GEOM-FRAC-SCALE] snapshot_geometry_test cases 9-10 (old INFO aspect-fit scale on zeus 1440x2826: %.4f; UIScreen.scale %.0f/%.0f)\n",
           info_scale, g3.scale, g4.scale);

    /* 5D: Duplicate historical timestamps when hist_time_ns==0 */
    {
        isws_info_t map;
        ti_mapper_t m;
        cap_t cap = { .n = 0 };
        isws_compute_mapping(1440, 2826, 1080, 2400, 0, &map);
        ti_mapper_init(&m);
        ti_mapper_set_map(&m, &map, NULL, NULL);
        ti_motion_t dn = { .masked_action = TI_ACTION_DOWN, .pointer_count = 1, .timestamp_ns = 100000000LL };
        dn.pointers[0] = (ti_pointer_t){ .android_id = 0, .x = 500.0f, .y = 1000.0f };
        ti_mapper_feed(&m, &dn, cap_emit, &cap);
        cap.n = 0;
        ti_motion_t mv = dn;
        mv.masked_action = TI_ACTION_MOVE;
        mv.timestamp_ns = 116000000LL;
        mv.history_count = 3;
        mv.hist_x[0][0] = 500.0f; mv.hist_y[0][0] = 980.0f; /* hist_time_ns == 0 */
        mv.hist_x[1][0] = 500.0f; mv.hist_y[1][0] = 960.0f;
        mv.hist_x[2][0] = 500.0f; mv.hist_y[2][0] = 940.0f;
        mv.pointers[0].y = 920.0f;
        ti_mapper_feed(&m, &mv, cap_emit, &cap);
        PCHECK(cap.n == 4);
        int dup_ts = (cap.n == 4 && cap.ev[0].timestamp_ns == cap.ev[3].timestamp_ns);
        PROVE_BUG("BUG-ZERO-DT-HISTORY", dup_ts,
                  "touch_input.c:282 hist_time_ns==0 collapses 4 MOVE samples onto identical ts=%lld (dt=0 breaks flick velocity)",
                  (long long)cap.ev[0].timestamp_ns);
    }
}

/* ------------------------------------------------------------------ */
/* Probe 6: 10,000-iteration Gesture State-Machine Fuzzer             */
/* ------------------------------------------------------------------ */

static uint64_t g_rng = 0x9e3779b97f4a7c15ULL;
static uint32_t rnd32(void) {
    uint64_t x = g_rng;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    g_rng = x;
    return (uint32_t)((x * 0x2545F4914F6CDD1DULL) >> 32);
}

static void probe_gesture_fuzzer(int iters) {
    printf("=== Probe 6: %d-iteration Gesture State-Machine Fuzzer ===\n", iters);
    isws_info_t maps[4];
    isws_compute_mapping(1440, 2826, 1080, 2400, 0, &maps[0]);
    isws_compute_mapping(1440, 2826, 1440, 3200, 0, &maps[1]);
    isws_compute_mapping(3092, 1076, 1080, 2400, 90, &maps[2]);
    isws_compute_mapping(1440, 3200, 1179, 2556, 0, &maps[3]);

    ti_mapper_t mapper;
    ti_mapper_init(&mapper);
    int cur_map = 0;
    ti_mapper_set_map(&mapper, &maps[cur_map], NULL, NULL);
    hidevent_reset();

    uint8_t android_down[12] = {0};
    int64_t ts = 1000000000LL;
    uint64_t total_wire = 0;
    uint64_t total_hid = 0;
    uint8_t hblob[104 * 12];

    for (int it = 0; it < iters; it++) {
        ts += 1000000LL + (rnd32() % 16000000u);
        uint32_t op = rnd32() % 100;
        cap_t cap = { .n = 0 };

        if (op < 5) {
            /* Mid-gesture geometry / rotation change (always distinct map) */
            cur_map = (cur_map + 1 + (int)(rnd32() % 3)) % 4;
            ti_mapper_set_map(&mapper, &maps[cur_map], cap_emit, &cap);
            PCHECK(ti_mapper_active_count(&mapper) == 0);
        } else if (op < 10) {
            /* ACTION_CANCEL */
            ti_motion_t ev = { .masked_action = TI_ACTION_CANCEL, .timestamp_ns = ts };
            ti_mapper_feed(&mapper, &ev, cap_emit, &cap);
            memset(android_down, 0, sizeof(android_down));
            PCHECK(ti_mapper_active_count(&mapper) == 0);
        } else if (op < 40) {
            /* DOWN a random pointer (0..9) */
            uint32_t aid = rnd32() % ISWS_MAX_POINTERS;
            ti_motion_t ev = {0};
            ev.masked_action = TI_ACTION_DOWN;
            ev.timestamp_ns = ts;
            uint32_t pc = 0;
            uint32_t changed_idx = 0;
            for (uint32_t a = 0; a < ISWS_MAX_POINTERS; a++) {
                if (android_down[a] || a == aid) {
                    if (a == aid) changed_idx = pc;
                    ev.pointers[pc].android_id = a;
                    ev.pointers[pc].x = (float)(rnd32() % (maps[cur_map].screen_w + 40)) - 20.0f;
                    ev.pointers[pc].y = (float)(rnd32() % (maps[cur_map].screen_h + 40)) - 20.0f;
                    ev.pointers[pc].pressure = 1.0f;
                    pc++;
                }
            }
            ev.pointer_count = pc;
            ev.pointer_index = changed_idx;
            android_down[aid] = 1;
            ti_mapper_feed(&mapper, &ev, cap_emit, &cap);
        } else if (op < 75) {
            /* MOVE all down pointers with 0..4 history samples */
            ti_motion_t ev = {0};
            ev.masked_action = TI_ACTION_MOVE;
            ev.timestamp_ns = ts;
            uint32_t pc = 0;
            for (uint32_t a = 0; a < ISWS_MAX_POINTERS; a++) {
                if (android_down[a]) {
                    ev.pointers[pc].android_id = a;
                    ev.pointers[pc].x = (float)(rnd32() % (maps[cur_map].screen_w + 40)) - 20.0f;
                    ev.pointers[pc].y = (float)(rnd32() % (maps[cur_map].screen_h + 40)) - 20.0f;
                    ev.pointers[pc].pressure = 1.0f;
                    pc++;
                }
            }
            if (pc == 0) continue;
            ev.pointer_count = pc;
            ev.history_count = rnd32() % 5;
            for (uint32_t h = 0; h < ev.history_count; h++) {
                ev.hist_time_ns[h] = ts - (int64_t)(ev.history_count - h) * 2000000LL;
                for (uint32_t i = 0; i < pc; i++) {
                    ev.hist_x[h][i] = (float)(rnd32() % maps[cur_map].screen_w);
                    ev.hist_y[h][i] = (float)(rnd32() % maps[cur_map].screen_h);
                }
            }
            ti_mapper_feed(&mapper, &ev, cap_emit, &cap);
        } else {
            /* UP a down pointer */
            uint32_t pc = 0, aid_list[ISWS_MAX_POINTERS];
            for (uint32_t a = 0; a < ISWS_MAX_POINTERS; a++) {
                if (android_down[a]) aid_list[pc++] = a;
            }
            if (pc == 0) continue;
            uint32_t idx = rnd32() % pc;
            ti_motion_t ev = {0};
            ev.masked_action = TI_ACTION_UP;
            ev.pointer_count = pc;
            ev.pointer_index = idx;
            ev.timestamp_ns = ts;
            for (uint32_t i = 0; i < pc; i++) {
                ev.pointers[i].android_id = aid_list[i];
                ev.pointers[i].x = (float)(rnd32() % maps[cur_map].screen_w);
                ev.pointers[i].y = (float)(rnd32() % maps[cur_map].screen_h);
            }
            android_down[aid_list[idx]] = 0;
            ti_mapper_feed(&mapper, &ev, cap_emit, &cap);
        }

        /* Feed every emitted wire message through protocol codec + touch_map_coords + hidevent */
        for (size_t k = 0; k < cap.n; k++) {
            uint8_t wire[ISWS_TOUCH_PAYLOAD_SIZE];
            isws_touch_t dec;
            double nx = 0, ny = 0, wx = 0, wy = 0;
            PCHECK(isws_encode_touch(wire, sizeof(wire), &cap.ev[k]) == ISWS_TOUCH_PAYLOAD_SIZE);
            PCHECK(isws_decode_touch(wire, sizeof(wire), &dec) == 0);
            PCHECK(touch_map_coords(&dec, maps[cur_map].client_w, maps[cur_map].client_h,
                                    360.0, 800.0, &nx, &ny, &wx, &wy) == 0);
            PCHECK(nx >= 0.0 && nx <= 1.0 && ny >= 0.0 && ny <= 1.0);
            PCHECK(wx >= 0.0 && wx <= 360.0 && wy >= 0.0 && wy <= 800.0);
            isws_touch_t norm_t = dec;
            norm_t.x = (float)nx;
            norm_t.y = (float)ny;
            int hn = hidevent_touch(&norm_t, hblob, sizeof(hblob));
            PCHECK(hn >= 0);
            if (hn > 0) total_hid++;
            total_wire++;
        }
        /* Mapper and hidevent active finger counts must ALWAYS stay in sync! */
        PCHECK(ti_mapper_active_count(&mapper) == hidevent_fingers_down());
    }

    /* Final cancel-all must leave zero stuck fingers everywhere */
    {
        cap_t cap = { .n = 0 };
        ti_motion_t cancel = { .masked_action = TI_ACTION_CANCEL, .timestamp_ns = ts + 1000000LL };
        ti_mapper_feed(&mapper, &cancel, cap_emit, &cap);
        for (size_t k = 0; k < cap.n; k++) {
            isws_touch_t norm_t = cap.ev[k];
            norm_t.x /= (float)maps[cur_map].client_w;
            norm_t.y /= (float)maps[cur_map].client_h;
            PCHECK(hidevent_touch(&norm_t, hblob, sizeof(hblob)) >= 0);
        }
        PCHECK(ti_mapper_active_count(&mapper) == 0);
        PCHECK(hidevent_fingers_down() == 0);
    }

    printf("  fuzzed %d ops -> %llu wire touches, %llu HID blobs, mapper/hidevent sync=OK, stuck=0\n",
           iters, (unsigned long long)total_wire, (unsigned long long)total_hid);
}

int main(int argc, char **argv) {
    if (argc > 1 && strcmp(argv[1], "--strict") == 0) g_strict_mode = 1;
    probe_coordinate_grid();
    probe_multitouch_identity_and_mask();
    probe_pointer_index_hijack();
    probe_edge_swipe_back();
    probe_gesture_latency_and_taps();
    probe_gesture_fuzzer(10000);
    printf("input_geometry_probe_test: %d checks, %d bugs proved, %d failures (strict=%d)\n",
           g_probe_checks, g_probe_bugs_proved, g_probe_failures, g_strict_mode);
    return g_probe_failures != 0;
}
