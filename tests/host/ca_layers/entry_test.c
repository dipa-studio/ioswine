/* Exercise the production tick up to its real window-list/capture boundary.
 * Reuse the existing UIKit/dispatch mock so classic and retained are tested
 * with exactly the same window objects and selector dispatch. */
#define main classic_regression
#include "../snapshot_test.c"
#undef main

static unsigned captured, ended;
static int layers;
static int obs_seen, obs_complete, capture_accept = 1;
static unsigned anim_key_probes;

static void *counting_objc_msgSend(void *obj, void *sel, ...) {
    if (obj && ((mock_obj_t *)obj)->kind == KIND_LAYER && sel_eq(sel, "animationKeys")) {
        ++anim_key_probes;
        return ((mock_obj_t *)obj)->items[1];
    }
    if (obj && sel_eq(sel, "objectAtIndex:")) {
        __builtin_va_list ap;
        __builtin_va_start(ap, sel);
        uint64_t idx = __builtin_va_arg(ap, uint64_t);
        __builtin_va_end(ap);
        return mock_objc_msgSend_id(obj, sel, idx);
    }
    if (obj && (sel_eq(sel, "respondsToSelector:") || sel_eq(sel, "isKindOfClass:"))) {
        __builtin_va_list ap;
        __builtin_va_start(ap, sel);
        void *arg = __builtin_va_arg(ap, void *);
        __builtin_va_end(ap);
        return mock_objc_msgSend_id(obj, sel, arg);
    }
    return mock_objc_msgSend_id(obj, sel);
}

static void *counting_dlsym(const char *name) {
    if (strcmp(name, "objc_msgSend") == 0) return (void *)counting_objc_msgSend;
    return mock_dlsym(name);
}

static const char *env(const char *name) {
    return !strcmp(name, "IOSWINE_CA_LAYERS") ? (layers ? "1" : NULL) : test_getenv(name);
}
int ca_layer_capture_animation_observation(int *seen_animation, int *complete_observation) {
    if (seen_animation) *seen_animation = obs_seen;
    if (complete_observation) *complete_observation = obs_complete;
    return obs_complete;
}
int ca_layer_capture(void *(*resolve)(const char *), void *const *roots, size_t count, uint32_t w, uint32_t h,
                     double scale) {
    assert(resolve("objc_msgSend"));
    assert(count == 2 && w == 720 && h == 1600 && scale == 2);
    assert(((mock_obj_t *)roots[0])->tag == 10 && ((mock_obj_t *)roots[1])->tag == 20);
    captured++;
    return capture_accept;
}
void ca_layer_capture_shutdown(void) { ended++; }

int main(void) {
    assert(!classic_regression());
    reset_all();
    snapshot_test_ops_t ops = g_ops;
    ops.getenv_fn = env;
    ops.dlsym_default = counting_dlsym;
    snapshot_test_configure(&ops);
    g_env_snapshot = "0";
    snapshot_init();
    assert(!snapshot_is_started());
    layers = 1;
    g_env_png = "/never/write/a/cpu/frame.png";
    snapshot_init();
    assert(snapshot_is_started() && g_last_dispatch_when == 1000000000 / 60);
    mock_obj_t screen = {.kind = KIND_SCREEN, .scale = 2};
    mock_obj_t back = {.kind = KIND_LAYER, .tag = 10, .no_layer_render = 1};
    mock_obj_t front = {.kind = KIND_LAYER, .tag = 20};
    mock_obj_t win = {
        .kind = KIND_WINDOW, .alpha = 1, .bounds = {{0, 0}, {360, 800}}, .screen = &screen, .layer = &back};
    mock_obj_t top = win;
    top.layer = &front;
    top.level = 1;
    mock_obj_t wins = {.kind = KIND_ARRAY, .count = 2, .items = {&top, &win}};
    mock_obj_t app = {.kind = KIND_APP, .legacy_windows = &wins};
    g_shared_app = &app;
    g_now_ns = 5000000000ULL;

    /* Frame 1: complete_observation=1, seen_animation=0 -> skips snap_layer_animating! */
    obs_seen = 0;
    obs_complete = 1;
    capture_accept = 1;
    anim_key_probes = 0;
    g_last_dispatch_cb(g_last_dispatch_ctx);
    assert(captured == 1 && snapshot_frame_no() == 1 && !g_render_count && !g_present_calls && !g_png_calls &&
           g_last_bitmap_info == 0 && anim_key_probes == 0);

    /* Animation starts; heartbeat tick with complete_observation=1, seen_animation=1
     * skips the redundant animationKeys tree walk AND keeps 60 Hz active! */
    mock_obj_t keys = {.kind = KIND_ARRAY, .count = 1};
    front.items[1] = &keys;
    capture_accept = 0;
    obs_seen = 1;
    obs_complete = 1;
    snapshot_test_animation_added();
    g_last_dispatch_cb(g_last_dispatch_ctx);
    assert(captured == 2 && anim_key_probes == 0);
    g_now_ns += 1500000000ULL; /* expire active window; heartbeat due */
    snapshot_test_tick();      /* heartbeat: capture says seen=1, complete=1 -> 0 fallback probes */
    assert(captured == 3 && anim_key_probes == 0);
    g_now_ns += 16000000ULL;
    snapshot_test_tick();      /* still animating -> continues 60 Hz sampling */
    assert(captured == 4 && anim_key_probes == 0);

    /* Animation ends on an unchanged heartbeat tick with complete_observation=1, seen_animation=0:
     * skips fallback walk AND drops back to heartbeat cadence! */
    front.items[1] = NULL;
    obs_seen = 0;
    obs_complete = 1;
    g_now_ns += 100000000ULL;  /* heartbeat due */
    snapshot_test_tick();
    assert(captured == 5 && anim_key_probes == 0);
    g_now_ns += 16000000ULL;
    snapshot_test_tick();      /* idle -> skipped! */
    assert(captured == 5 && anim_key_probes == 0);

    /* Incomplete/clipped/declined capture (complete_observation=0): falls back to
     * snap_layer_animating on the heartbeat and detects the live animation! */
    front.items[1] = &keys;
    obs_seen = 0;
    obs_complete = 0;
    snapshot_test_animation_added();
    g_last_dispatch_cb(g_last_dispatch_ctx);
    assert(captured == 6);
    g_now_ns += 1500000000ULL;
    anim_key_probes = 0;
    snapshot_test_tick();      /* heartbeat with complete=0 -> MUST run fallback probe! */
    assert(captured == 7 && anim_key_probes > 0);
    g_now_ns += 16000000ULL;
    snapshot_test_tick();      /* fallback saw keys -> keeps sampling */
    assert(captured == 8);

    snapshot_shutdown();
    assert(ended == 1);
    puts("entry: opt-in, ordered UIWindow roots with CPU pump disabled, animation observation skip/fallback passed");
}
