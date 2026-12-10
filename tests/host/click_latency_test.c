/* Exercise the real FIFO and UIWindow handoff using touch_test's virtual CF
 * clock. Measure only delay added after main becomes available. */
#define main touch_suite_main
#include "touch_test.c"
#undef main

static unsigned frame_requests;
static uint64_t frame_requested_at;
void snapshot_request_interaction_frame(void) {
    ++frame_requests;
    frame_requested_at = g_mach_ticks;
}

int main(void) {
    timed_setup();
    g_unrelated_action = 1; /* No timer enrolled for this control's touch. */
    timed_phase(ISWS_TOUCH_DOWN, 0, 0, 107);
    uint64_t wire_up = g_mach_ticks + 39000000;
    timed_phase(ISWS_TOUCH_UP, 0, 39, 107);
    g_present_ns += 40000000;
    g_mach_ticks += 40000000;
    uint64_t available = g_mach_ticks;
    run_timers_to_idle();
    CHECK(g_phase_seq_n == 2 && g_phase_seq[1] == 3 && g_track_action == 1);
    CHECK(g_phase_ticks[1] >= available && g_phase_ticks[1] - wire_up < 2000000);
    CHECK(frame_requests == 2 && frame_requested_at - g_phase_ticks[1] < 1000000);
    CHECK_NEAR(g_phase_touch_secs[1] - g_phase_touch_secs[0], .039, 1e-8);

    timed_setup();
    g_switch_delay = .020;
    timed_phase(ISWS_TOUCH_DOWN, 0, 0, 107);
    timed_phase(ISWS_TOUCH_UP, 0, 200, 107);
    run_timers_to_idle();
    CHECK(g_switch_on && g_press_fires == 1);
    CHECK_NEAR(g_phase_ticks[1] - g_phase_ticks[0], 25000000, 8);

    timed_setup();
    g_switch_delay = .020;
    g_register_ns = 257000000; /* recognizer already overdue by 237 ms */
    timed_phase(ISWS_TOUCH_DOWN, 0, 0, 107);
    timed_phase(ISWS_TOUCH_UP, 0, 20, 107);
    run_timers_to_idle();
    CHECK(g_press_fires == 1 && g_switch_on);

    timed_setup();
    g_context_gesture = 1;
    timed_phase(ISWS_TOUCH_DOWN, 0, 0, 107);
    timed_phase(ISWS_TOUCH_UP, 0, 500, 107);
    g_present_ns += 500000000;
    run_timers_to_idle();
    CHECK(g_press_fires == 1 && g_phase_seq_n == 2);
    CHECK_NEAR(g_phase_ticks[1] - g_phase_ticks[0], 500001000, 8);

    test_backlogged_long_press(0);
    test_backlogged_long_press(1);
    printf("click_latency_test: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures != 0;
}
