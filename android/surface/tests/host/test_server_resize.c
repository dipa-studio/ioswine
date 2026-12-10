/*
 * Host unit test for the presenter server resize wiring
 * (android/surface/src/server/server.c, 021 lane 09).
 *
 * server.c is the presenter core behind PresenterActivity's JNI layer
 * (presenter_jni.c), so the test compiles it on host against the stub
 * Android headers in stubs/ (fake ANativeWindow, fake AConfiguration,
 * log capture) and drives its static on_cmd and the presenter_* entry
 * points directly by including server.c. The stubs are test-only and
 * never ship in the APK.
 *
 *   cc -std=c11 -Wall -Wextra -I stubs -I ../../src/common \
 *      -I ../../src/server test_server_resize.c \
 *      ../../src/server/sysinfo.c \
 *      ../../src/common/protocol.c ../../src/common/touch_input.c \
 *      stubs/test_server_stubs.c -o test_server_resize -lpthread
 *
 * Covers: CONFIG_CHANGED and APP_CMD_WINDOW_RESIZED both route
 * through on_window_size_changed (021: CONFIG_CHANGED was an inline
 * duplicate of the helper and WINDOW_RESIZED was unhandled, so a
 * resize arriving as WINDOW_RESIZED never re-validated the mapping
 * and the helper was dead code), the 020 lane 05 regression case
 * (a 1080x2400 mapping applied to a 1440x3200 buffer), and the
 * launcher-mode resize (no client yet: launcher screen repaints,
 * mapping stays invalid).
 *
 * RED check: on the unpatched tree the test reports 33 checks,
 * 10 failures. The functional failures are the WINDOW_RESIZED
 * ones: test_window_resized_revalidates (mapping stays 1440x3200
 * while the window is 720x1600, plus the shared-path memcmp) and
 * test_resize_launcher_no_hello (window size never moves to
 * 720x1600). The other two failures are the new "geometry
 * config-changed:" / "config-changed:" log tags: the unpatched
 * CONFIG_CHANGED body logs "config changed:" and never emits a
 * geometry line, so the tag assertions fail while the mapping
 * assertions in that case still pass (the launcher's inline body
 * did refresh the mapping; the wiring preserves it).
 */
/* Must precede every system include: server.c needs clock_gettime,
 * struct ucred and SO_PEERCRED (all _GNU_SOURCE-gated), and it
 * defines _GNU_SOURCE itself only at its own top, after this file's
 * includes have already pulled the headers in. Defining it here
 * makes the identical define in server.c a silent no-op. */
#define _GNU_SOURCE

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdatomic.h>
#include <pthread.h>
#include <sys/time.h>

#include "android/log.h"
#include "android/native_window.h"
#include "android/configuration.h"
#include "android/choreographer.h"
#include "presenter_host.h"
#include "sysinfo.h"

/* Run launcher/stop/purge callbacks in a controlled order, without threads or su. */
static struct { void *(*run)(void *); void *arg; } workers[3];
static size_t worker_count;
static isws_app_t launched_app;
static isws_launch_opts_t launched_opts;
static isws_app_t purged_app = ISWS_APP_COUNT;
static void *launch_thread(void *arg);
static void *stop_thread(void *arg);
static void *purge_thread(void *arg);
static int defer_worker(pthread_t *thread, const pthread_attr_t *attrs,
                        void *(*run)(void *), void *arg) {
    if (run != launch_thread && run != stop_thread && run != purge_thread)
        return pthread_create(thread, attrs, run, arg);
    if (worker_count >= sizeof(workers) / sizeof(workers[0])) abort();
    workers[worker_count].run = run;
    workers[worker_count++].arg = arg;
    *thread = pthread_self();
    return 0;
}

static int detach_worker(pthread_t thread) {
    return pthread_equal(thread, pthread_self()) ? 0 : pthread_detach(thread);
}

static int test_launch(isws_app_t app, const isws_launch_opts_t *opts, int cancel_fd, const char *gate, char *err, size_t cap) {
    (void)cancel_fd; (void)gate;
    (void)err; (void)cap;
    launched_app = app;
    launched_opts = *opts;
    return 143; /* stopped */
}

static int stop_calls, stop_failures; /* the first stop_failures calls fail */
static int test_stop(char *err, size_t cap) {
    if (stop_calls++ < stop_failures) {
        snprintf(err, cap, "pid 77 did not exit (state D)\nEnforcing");
        return -1;
    }
    snprintf(err, cap, "Enforcing");
    return 0;
}

static int test_purge(isws_app_t app, int64_t *freed_kb) {
    purged_app = app;
    *freed_kb = 1024;
    return 0;
}

static void test_probe(isws_sysinfo_t *out, isws_app_t app);
static void *g_last_vsync_cookie;
static void test_post_vsync_cb(AChoreographer *c, AChoreographer_frameCallback64 cb, void *data) {
    g_last_vsync_cookie = data;
    AChoreographer_postFrameCallback64(c, cb, data);
}
static void check_unlock_and_post_locks(void);
static int32_t test_unlock_and_post(ANativeWindow *window) {
    check_unlock_and_post_locks();
    return ANativeWindow_unlockAndPost(window);
}

/* White-box: on_cmd, on_window_size_changed, g_s. */
#define pthread_create defer_worker
#define pthread_detach detach_worker
#define isws_launch_app_blocking test_launch
#define isws_stop_loader test_stop
#define isws_purge_app_cache test_purge
#define isws_sysinfo_collect test_probe
#define AChoreographer_postFrameCallback64 test_post_vsync_cb
#define ANativeWindow_unlockAndPost test_unlock_and_post
#include "server.c"
#undef ANativeWindow_unlockAndPost
#undef AChoreographer_postFrameCallback64
#undef isws_sysinfo_collect
#undef isws_purge_app_cache
#undef isws_stop_loader
#undef isws_launch_app_blocking
#undef pthread_detach
#undef pthread_create

static int g_failures = 0;
static int g_checks = 0;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        g_failures++; \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

static int g_unlock_post_calls;
static void check_unlock_and_post_locks(void) {
    g_unlock_post_calls++;
    /* ANativeWindow_unlockAndPost must run outside g_s.lock with draw_lock held. */
    int lock_rc = pthread_mutex_trylock(&g_s.lock);
    CHECK(lock_rc == 0);
    if (lock_rc == 0) pthread_mutex_unlock(&g_s.lock);
    int draw_rc = pthread_mutex_trylock(&g_s.draw_lock);
    CHECK(draw_rc == EBUSY);
    if (draw_rc == 0) pthread_mutex_unlock(&g_s.draw_lock);
}

static struct isws_host g_app;
static ANativeWindow *g_win;
static AConfiguration *g_cfg;

/* Use android_main's state initialization without its workers or looper. */
static void test_state_init(int32_t win_w, int32_t win_h, bool have_hello,
                            uint32_t client_w, uint32_t client_h) {
    g_win = test_window_create(win_w, win_h);
    g_cfg = test_config_create(ACONFIGURATION_ORIENTATION_PORT);
    memset(&g_app, 0, sizeof(g_app));
    pthread_mutex_init(&g_app.mutex, NULL);
    g_app.window = g_win;
    g_app.config = g_cfg;
    g_app.activity = NULL;
    if (!init_server_state(&g_app)) abort();
    g_s.selected_app = ISWS_APP_AIDOKU; /* each independent test starts at the default */
    g_s.have_hello = have_hello;
    if (have_hello) {
        g_s.hello.version = ISWS_VERSION;
        g_s.hello.width = client_w;
        g_s.hello.height = client_h;
        g_s.hello.stride = client_w * 4u;
        g_s.hello.format = ISWS_FORMAT_BGRA8888_PREMUL;
        g_s.hello.flags = 0;
    }
    test_log_reset();
}

static void test_state_fini(void) {
    finish_server(NULL);
    pthread_mutex_destroy(&g_app.mutex);
    test_window_destroy(g_win);
    g_win = NULL;
    free(g_cfg);
    g_cfg = NULL;
}

/* Assert the stored mapping covers the given window exactly. */
static void check_mapping_covers(int32_t win_w, int32_t win_h) {
    int32_t x0, y0, x1, y1;
    CHECK(g_s.mapping_valid);
    CHECK(g_s.mapping.screen_w == (uint32_t)win_w);
    CHECK(g_s.mapping.screen_h == (uint32_t)win_h);
    CHECK(g_s.window_w == win_w && g_s.window_h == win_h);
    isws_dest_rect(&g_s.mapping, &x0, &y0, &x1, &y1);
    CHECK(x0 == 0 && y0 == 0 && x1 == win_w && y1 == win_h);
}

static void test_config_changed_revalidates(void) {
    /* 020 lane 05 regression setup: Aidoku client 1440x3200, window
     * still 1080x2400, so INIT_WINDOW computes a 1080x2400 mapping. */
    test_state_init(1080, 2400, true, 1440, 3200);
    on_cmd(&g_app, APP_CMD_INIT_WINDOW);
    CHECK(g_s.mapping_valid);
    CHECK(g_s.mapping.screen_w == 1080u && g_s.mapping.screen_h == 2400u);

    /* Window grows to the full 1440x3200; CONFIG_CHANGED must
     * re-validate the mapping instead of painting 1:1 into the
     * bigger buffer (180 px left margin, 400 px top bar). */
    test_window_resize(g_win, 1440, 3200);
    test_log_reset();
    on_cmd(&g_app, APP_CMD_CONFIG_CHANGED);
    check_mapping_covers(1440, 3200);
    CHECK(test_log_contains("geometry config-changed: window=1440x3200"));
    CHECK(test_log_contains("config-changed: window 1440x3200 rotation=0"));
    test_state_fini();
}

static void test_window_resized_revalidates(void) {
    isws_info_t before;
    test_state_init(1080, 2400, true, 1440, 3200);
    on_cmd(&g_app, APP_CMD_INIT_WINDOW);
    test_window_resize(g_win, 1440, 3200);
    on_cmd(&g_app, APP_CMD_CONFIG_CHANGED);
    check_mapping_covers(1440, 3200);

    /* Same resize, now delivered as WINDOW_RESIZED: the 021 gate.
     * On the unpatched tree this command is unhandled and the
     * mapping stays 1440x3200 while the window is 720x1600. */
    test_window_resize(g_win, 720, 1600);
    test_log_reset();
    on_cmd(&g_app, APP_CMD_WINDOW_RESIZED);
    check_mapping_covers(720, 1600);
    CHECK(test_log_contains("geometry window-resized: window=720x1600"));
    CHECK(test_log_contains("window-resized: window 720x1600 rotation=0"));

    /* Shared-path pin: back to 1440x3200 via WINDOW_RESIZED must
     * produce byte-identical mapping state to the CONFIG_CHANGED
     * path for the same window size. */
    test_window_resize(g_win, 1440, 3200);
    on_cmd(&g_app, APP_CMD_WINDOW_RESIZED);
    before = g_s.mapping;
    test_window_resize(g_win, 720, 1600);
    on_cmd(&g_app, APP_CMD_CONFIG_CHANGED);
    test_window_resize(g_win, 1440, 3200);
    on_cmd(&g_app, APP_CMD_WINDOW_RESIZED);
    CHECK(memcmp(&before, &g_s.mapping, sizeof(before)) == 0);
    test_state_fini();
}

static bool window_black(int32_t w, int32_t h) {
    for (size_t i = 0; i < (size_t)w * (size_t)h; ++i)
        if (g_win->bits[i]) return false;
    return true;
}

static void test_resize_launcher_no_hello(void) {
    /* No client connected yet: a resize must blank the guest view at the
     * new size (never a stale frame or garbage behind the Java launcher)
     * and must not invent a mapping without a hello. */
    test_state_init(1080, 2400, false, 0, 0);
    on_cmd(&g_app, APP_CMD_INIT_WINDOW);
    CHECK(!g_s.mapping_valid);
    CHECK(window_black(1080, 2400));
    test_window_resize(g_win, 1440, 3200);
    test_log_reset();
    on_cmd(&g_app, APP_CMD_CONFIG_CHANGED);
    CHECK(!g_s.mapping_valid);
    CHECK(g_s.window_w == 1440 && g_s.window_h == 3200);
    CHECK(window_black(1440, 3200));
    test_window_resize(g_win, 720, 1600);
    on_cmd(&g_app, APP_CMD_WINDOW_RESIZED);
    CHECK(!g_s.mapping_valid);
    CHECK(g_s.window_w == 720 && g_s.window_h == 1600);
    test_state_fini();
}

static void test_resize_no_window(void) {
    /* TERM_WINDOW then a resize: no window, no crash, no mapping. */
    test_state_init(1080, 2400, true, 1440, 3200);
    on_cmd(&g_app, APP_CMD_INIT_WINDOW);
    on_cmd(&g_app, APP_CMD_TERM_WINDOW);
    CHECK(!g_s.mapping_valid);
    CHECK(g_s.window == NULL);
    on_cmd(&g_app, APP_CMD_WINDOW_RESIZED);
    CHECK(!g_s.mapping_valid);
    on_cmd(&g_app, APP_CMD_CONFIG_CHANGED);
    CHECK(!g_s.mapping_valid);
    test_state_fini();
}

static void test_side_bar_with_resized_buffer(void) {
    /* The buffer can be a different resolution/aspect than the input window.
     * Check the bottom scanline, away from the overlay, in both spaces. */
    test_state_init(680, 400, true, 320, 200);
    g_cfg->orientation = ACONFIGURATION_ORIENTATION_LAND;
    g_cfg->density = 320;
    g_app.contentRect = (ARect){40, 0, 680, 400};
    on_cmd(&g_app, APP_CMD_INIT_WINDOW);
    uint32_t pixels[320 * 200];
    memset(pixels, 0xff, sizeof(pixels));
    pixels[100 * 320 + 160] = 0xff123456;
    g_s.mem = (uint8_t *)pixels;
    int sockets[2] = {-1, -1};
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    g_s.client_fd = sockets[0];
    isws_present_t p = {.damage_count = 1, .damage = {{0, 0, 1, 1}}};
    uint64_t bytes;
    g_win->buf_w = 340;
    g_win->buf_h = 160;
    CHECK(present_frame(&p, &bytes) == 0);
    CHECK(bytes == sizeof(pixels));
    CHECK(g_s.mapping.screen_w == 680 && g_s.mapping.screen_h == 400);
    float x, y;
    CHECK(isws_screen_to_client(&g_s.mapping, 39, 399, &x, &y) == -1);
    CHECK(isws_screen_to_client(&g_s.mapping, 40, 399, &x, &y) == 0 && x == 0 && y == 199);
    CHECK(g_win->bits[159 * 340 + 19] == 0);
    CHECK(g_win->bits[159 * 340 + 20] == 0xffffffff);
    CHECK(isws_screen_to_client(&g_s.mapping, 360, 200, &x, &y) == 0 && x == 160 && y == 100);
    CHECK(g_win->bits[80 * 340 + 180] == 0xff563412);

    /* A buffer-only resize during a cached-frame redraw (revealing the
     * covered guest view) must not move the guest in window coordinates. */
    isws_info_t before = g_s.mapping;
    g_win->buf_w = 510;
    g_win->buf_h = 200;
    presenter_set_viewer_visible(false);
    presenter_set_viewer_visible(true);
    CHECK(memcmp(&before, &g_s.mapping, sizeof(before)) == 0);
    CHECK(g_win->bits[199 * 510 + 29] == 0);
    CHECK(g_win->bits[199 * 510 + 30] == 0xffffffff);
    CHECK(g_win->bits[100 * 510 + 270] == 0xff563412);
    uint8_t wire[ISWS_HEADER_SIZE + ISWS_INFO_PAYLOAD_SIZE];
    CHECK(recv(sockets[1], wire, sizeof(wire), MSG_DONTWAIT) == -1 && errno == EAGAIN);

    /* Android moves the bar to the other side. No speculative bottom
     * padding, even with a known density, or when the bar disappears. */
    g_app.contentRect = (ARect){0, 0, 640, 400};
    on_cmd(&g_app, APP_CMD_CONTENT_RECT_CHANGED);
    uint16_t type, flags;
    uint32_t len;
    isws_info_t received;
    CHECK(recv(sockets[1], wire, sizeof(wire), MSG_DONTWAIT) == (ssize_t)sizeof(wire) &&
          isws_decode_header(wire, ISWS_HEADER_SIZE, &type, &flags, &len) == 0 &&
          type == ISWS_MSG_INFO && len == ISWS_INFO_PAYLOAD_SIZE &&
          isws_decode_info(wire + ISWS_HEADER_SIZE, len, &received) == 0 &&
          memcmp(&received, &g_s.mapping, sizeof(received)) == 0);
    CHECK(isws_screen_to_client(&g_s.mapping, 639, 399, &x, &y) == 0 && x == 319 && y == 199);
    CHECK(isws_screen_to_client(&g_s.mapping, 640, 399, &x, &y) == -1);
    CHECK(g_win->bits[199 * 510 + 479] == 0xffffffff);
    CHECK(g_win->bits[199 * 510 + 480] == 0);
    /* A real window resize can arrive at the draw path before its callback.
     * Preserve the 40px right inset, not the old absolute right edge. */
    test_window_resize(g_win, 720, 400);
    CHECK(present_frame(&p, &bytes) == 0);
    CHECK(g_s.mapping.screen_w == 720 && g_s.mapping.offset_x == 20);
    test_window_resize(g_win, 400, 720);
    g_cfg->orientation = ACONFIGURATION_ORIENTATION_PORT;
    on_cmd(&g_app, APP_CMD_CONFIG_CHANGED);
    CHECK(g_s.mapping.rotation == 0 && g_s.mapping.offset_x == 0 && g_s.mapping.offset_y == 203);
    test_window_resize(g_win, 720, 400);
    g_cfg->orientation = ACONFIGURATION_ORIENTATION_LAND;
    g_app.contentRect = (ARect){0, 0, 720, 400};
    on_cmd(&g_app, APP_CMD_WINDOW_RESIZED);
    CHECK(isws_screen_to_client(&g_s.mapping, 40, 399, &x, &y) == 0 && x == 0 && y == 199);
    g_s.mem = NULL; /* this fixture supplied stack pixels and owns both socket ends */
    g_s.client_fd = -1;
    close(sockets[0]);
    close(sockets[1]);
    test_state_fini();
}

static void test_bottom_gesture_area(void) {
    /* A host without measured insets keeps the 32dp portrait gesture strip. */
    test_state_init(1440, 3200, true, 720, 1600);
    g_app.config->density = 560;
    on_cmd(&g_app, APP_CMD_INIT_WINDOW);
    int32_t bottom;
    isws_dest_rect(&g_s.mapping, NULL, NULL, NULL, &bottom);
    CHECK(g_s.mapping.screen_h == 3200 && bottom == 3088);
    g_app.contentRect = (ARect){0, 0, 1440, 3000};
    on_cmd(&g_app, APP_CMD_CONTENT_RECT_CHANGED);
    isws_dest_rect(&g_s.mapping, NULL, NULL, NULL, &bottom);
    CHECK(bottom == 3000);
    test_state_fini();

    /* The Activity lays the guest view out clear of every inset: the whole
     * SurfaceView is guest viewport, with no guessed gesture strip. */
    test_state_init(1440, 2860, true, 1440, 3200);
    g_app.config->density = 560;
    g_app.insets_exact = true;
    g_app.contentRect = (ARect){0, 0, 1440, 2860};
    on_cmd(&g_app, APP_CMD_INIT_WINDOW);
    int32_t x0, y0, x1;
    isws_dest_rect(&g_s.mapping, &x0, &y0, &x1, &bottom);
    CHECK(g_s.gesture_px == 0 && y0 == 0 && bottom == 2860);
    CHECK(x0 == 77 && x1 == 1364); /* 1287 wide, centred */
    float x, y;
    CHECK(isws_screen_to_client(&g_s.mapping, 76, 2859, &x, &y) == -1);
    CHECK(isws_screen_to_client(&g_s.mapping, 77, 2859, &x, &y) == 0 && x == 0 && y > 3190);
    CHECK(isws_screen_to_client(&g_s.mapping, 1363, 0, &x, &y) == 0 && x > 1430 && y == 0);
    CHECK(isws_screen_to_client(&g_s.mapping, 1364, 0, &x, &y) == -1);
    test_state_fini();
}

static void test_pick_and_launch(bool stop_finishes_first) {
    test_state_init(400, 600, false, 0, 0);
    g_app.contentRect.bottom = 520;
    on_cmd(&g_app, APP_CMD_INIT_WINDOW);
    CHECK(g_s.selected_app == ISWS_APP_AIDOKU);
    CHECK(presenter_select_app(ISWS_APP_FEATHER) && g_s.selected_app == ISWS_APP_FEATHER);
    CHECK(presenter_select_app(ISWS_APP_YATTEE));
    CHECK(!presenter_select_app(ISWS_APP_COUNT) && !presenter_select_app((isws_app_t)-1));
    on_cmd(&g_app, APP_CMD_WINDOW_RESIZED);
    CHECK(g_s.selected_app == ISWS_APP_YATTEE);

    worker_count = 0;
    launched_app = ISWS_APP_COUNT;
    isws_launch_opts_t opts = {.renderer = ISWS_RENDERER_CPU, .screen = ISWS_SCREEN_1080X2400,
                               .credits = 2, .trustd = true, .playback = true};
    isws_launch_opts_t bad = opts;
    bad.credits = 3;
    CHECK(!presenter_launch(ISWS_APP_YATTEE, &bad) && worker_count == 0 && !g_s.launching);
    bad = opts;
    bad.renderer = ISWS_RENDERER_COUNT;
    CHECK(!presenter_launch(ISWS_APP_YATTEE, &bad) && worker_count == 0);
    CHECK(presenter_launch(ISWS_APP_YATTEE, &opts));
    CHECK(!presenter_launch(ISWS_APP_YATTEE, &opts)); /* a second tap while launching */
    CHECK(!presenter_launch(ISWS_APP_FEATHER, &opts));
    CHECK(!presenter_launch(g_s.selected_app, &opts)); /* stale launch hit */
    select_app(ISWS_APP_FEATHER);
    CHECK(g_s.selected_app == ISWS_APP_YATTEE && worker_count == 1);
    CHECK(g_s.launching && !g_s.stopping && g_s.have_launch_opts);

    CHECK(!g_s.have_hello && !g_s.sysinfo.loader_running && presenter_stop(false));
    CHECK(presenter_stop(true)); /* a repeated tap joins, never starts a second cleanup */
    reset_session_locked(); /* disconnect before the shell workers return */
    CHECK(g_s.launching && g_s.stopping && worker_count == 2);
    size_t first = stop_finishes_first ? 1 : 0;
    workers[first].run(workers[first].arg);
    CHECK(!presenter_launch(g_s.selected_app, &opts));
    select_app(ISWS_APP_FEATHER);
    CHECK(g_s.selected_app == ISWS_APP_YATTEE && worker_count == 2);
    CHECK(!launcher_idle_locked());
    workers[1 - first].run(workers[1 - first].arg);
    CHECK(launched_app == ISWS_APP_COUNT && launcher_idle_locked()); /* stopped before worker got CPU */
    CHECK(strstr(g_s.status_msg, "Stopped") != NULL);
    CHECK(g_s.last_launch_rc == 143 && (g_s.storage_pending & (1u << ISWS_APP_YATTEE)));

    g_s.sysinfo.loader_running = true; /* also covers an externally launched loader */
    select_app(ISWS_APP_FEATHER);
    CHECK(!presenter_launch(g_s.selected_app, &opts));
    CHECK(!presenter_launch(ISWS_APP_FEATHER, &opts));
    CHECK(g_s.selected_app == ISWS_APP_YATTEE && worker_count == 2);
    g_s.sysinfo.loader_running = false;
    g_s.sysinfo.trustd_running = true;
    g_s.sysinfo.launch_sh_running = g_s.sysinfo.metal_helper_running = true;
    uint64_t processes = g_s.process_generation;
    CHECK(!launcher_idle_locked() && presenter_stop(false));
    workers[2].run(workers[2].arg);
    /* A verified Stop frees Launch at once; a probe sampled earlier is dropped. */
    CHECK(!g_s.sysinfo.trustd_running && !g_s.sysinfo.launch_sh_running && !g_s.sysinfo.metal_helper_running);
    CHECK(g_s.process_generation == processes + 1 && launcher_idle_locked());
    CHECK(presenter_select_app(ISWS_APP_FEATHER));
    test_state_fini();
}

/* A process in uninterruptible sleep outlives the first cleanup: retry once,
 * then report it and keep the launcher busy until a probe sees it gone. */
static void test_stop_retry(void) {
    test_state_init(400, 600, false, 0, 0);
    worker_count = 0;
    stop_calls = 0;
    stop_failures = 1;
    g_s.sysinfo.loader_running = true;
    CHECK(presenter_stop(false) && worker_count == 1);
    workers[0].run(workers[0].arg);
    CHECK(stop_calls == 2 && !g_s.stopping && strstr(g_s.status_msg, "Stopped") != NULL);
    CHECK(!g_s.sysinfo.loader_running && launcher_idle_locked());

    worker_count = 0;
    stop_calls = 0;
    stop_failures = 2;
    g_s.sysinfo.loader_running = true;
    uint64_t processes = g_s.process_generation;
    CHECK(presenter_stop(true) && worker_count == 1);
    workers[0].run(workers[0].arg);
    CHECK(stop_calls == 2 && !g_s.stopping && g_s.process_generation == processes);
    CHECK(strstr(g_s.status_msg, "Session cleanup failed: pid 77 did not exit (state D)") != NULL);
    CHECK(g_s.sysinfo.loader_running && !launcher_idle_locked());
    CHECK(presenter_stop(true) && worker_count == 2); /* Stop stays available */
    stop_failures = 0;
    workers[1].run(workers[1].arg);
    CHECK(launcher_idle_locked());
    test_state_fini();
}

/* Cache clearing runs only on an idle, probed, rooted launcher and blocks
 * launches until the helper reports back. */
static void test_purge_cache(void) {
    test_state_init(400, 600, false, 0, 0);
    worker_count = 0;
    purged_app = ISWS_APP_COUNT;
    CHECK(!presenter_purge_cache(ISWS_APP_FEATHER)); /* not probed */
    g_s.sysinfo.probed = g_s.sysinfo.root_available = true;
    CHECK(!presenter_purge_cache(ISWS_APP_COUNT));
    g_s.sysinfo.loader_running = true;
    CHECK(!presenter_purge_cache(ISWS_APP_FEATHER));
    g_s.sysinfo.loader_running = false;
    g_s.storage_pending = 0;
    CHECK(presenter_purge_cache(ISWS_APP_FEATHER) && g_s.purging && worker_count == 1);
    CHECK(!presenter_purge_cache(ISWS_APP_AIDOKU) && worker_count == 1);
    isws_launch_opts_t opts;
    isws_launch_opts_default(&opts);
    CHECK(!presenter_launch(ISWS_APP_AIDOKU, &opts) && !g_s.launching);
    CHECK(document_import_target() < 0);
    workers[0].run(workers[0].arg);
    CHECK(purged_app == ISWS_APP_FEATHER && !g_s.purging);
    CHECK(strstr(g_s.status_msg, "Cleared 1.0 MB of Feather caches") != NULL);
    CHECK(g_s.storage_pending == 1u << ISWS_APP_FEATHER && g_s.probe_requested);
    CHECK(document_import_target() == ISWS_APP_AIDOKU);
    test_state_fini();
}

static void test_server_haptics_jni(void) {
    ANativeActivity act;
    test_jni_haptic_state_t jni;
    isws_haptic_t h;

    test_state_init(1080, 2400, true, 720, 1600);
    test_jni_haptic_init(&act, &jni);
    g_app.activity = &act;
    on_cmd(&g_app, APP_CMD_INIT_WINDOW);

    memset(&h, 0, sizeof(h));
    h.magic = ISWS_HAPTIC_MAGIC;
    h.version = ISWS_HAPTIC_VERSION;
    h.flags = ISWS_HAPTIC_FLAG_RESPECT_SYSTEM_SETTINGS;
    h.effect = ISWS_HAPTIC_EFFECT_IMPACT_MEDIUM;
    h.requested_effect = ISWS_HAPTIC_EFFECT_IMPACT_MEDIUM;
    h.source = ISWS_HAPTIC_SOURCE_IMPACT;
    h.intensity = 1.0f;
    h.duration_ms = 18u;
    h.seq = 1u;
    h.timestamp_ns = 1000LL;

    /* Before GAINED_FOCUS: unfocused host must skip haptics without calling JNI. */
    CHECK(!perform_haptic_feedback(&h));
    CHECK(jni.perform_calls == 0);

    /* GAINED_FOCUS + active window: performs via 1-arg View.performHapticFeedback(int). */
    on_cmd(&g_app, APP_CMD_GAINED_FOCUS);
    CHECK(perform_haptic_feedback(&h));
    CHECK(jni.perform_calls == 1);
    CHECK(jni.last_feedback_const == ANDROID_HFC_VIRTUAL_KEY);
    CHECK(jni.attach_count == 1 && jni.detach_count == 1);
    CHECK(jni.local_refs_outstanding == 0);

    /* Verify exact Android HapticFeedbackConstants mapping for key iOS effects. */
    h.effect = h.requested_effect = ISWS_HAPTIC_EFFECT_IMPACT_LIGHT;
    CHECK(perform_haptic_feedback(&h) && jni.last_feedback_const == ANDROID_HFC_CLOCK_TICK);
    h.effect = h.requested_effect = ISWS_HAPTIC_EFFECT_IMPACT_HEAVY;
    CHECK(perform_haptic_feedback(&h) && jni.last_feedback_const == ANDROID_HFC_LONG_PRESS);
    h.effect = h.requested_effect = ISWS_HAPTIC_EFFECT_IMPACT_SOFT;
    CHECK(perform_haptic_feedback(&h) && jni.last_feedback_const == ANDROID_HFC_KEYBOARD_RELEASE);
    h.effect = h.requested_effect = ISWS_HAPTIC_EFFECT_IMPACT_RIGID;
    CHECK(perform_haptic_feedback(&h) && jni.last_feedback_const == ANDROID_HFC_KEYBOARD_TAP);
    h.effect = h.requested_effect = ISWS_HAPTIC_EFFECT_SELECTION;
    CHECK(perform_haptic_feedback(&h) && jni.last_feedback_const == ANDROID_HFC_CLOCK_TICK);
    h.effect = h.requested_effect = ISWS_HAPTIC_EFFECT_NOTIFY_SUCCESS;
    CHECK(perform_haptic_feedback(&h) && jni.last_feedback_const == ANDROID_HFC_CONFIRM);
    h.effect = h.requested_effect = ISWS_HAPTIC_EFFECT_NOTIFY_WARNING;
    CHECK(perform_haptic_feedback(&h) && jni.last_feedback_const == ANDROID_HFC_GESTURE_THRESHOLD_ACTIVATE);
    h.effect = h.requested_effect = ISWS_HAPTIC_EFFECT_NOTIFY_ERROR;
    CHECK(perform_haptic_feedback(&h) && jni.last_feedback_const == ANDROID_HFC_REJECT);
    CHECK(jni.local_refs_outstanding == 0);

    /* Zero intensity and unmapped LEGACY_VIBRATE skip JNI cleanly. */
    {
        int calls_before = jni.perform_calls;
        h.effect = h.requested_effect = ISWS_HAPTIC_EFFECT_IMPACT_MEDIUM;
        h.intensity = 0.0f;
        CHECK(!perform_haptic_feedback(&h));
        h.intensity = 1.0f;
        h.effect = h.requested_effect = ISWS_HAPTIC_EFFECT_LEGACY_VIBRATE;
        CHECK(!perform_haptic_feedback(&h));
        CHECK(jni.perform_calls == calls_before);
    }

    /* Android system haptic setting disabled -> performHapticFeedback returns JNI_FALSE. */
    h.effect = h.requested_effect = ISWS_HAPTIC_EFFECT_IMPACT_MEDIUM;
    jni.perform_return_val = JNI_FALSE;
    CHECK(!perform_haptic_feedback(&h));
    CHECK(jni.local_refs_outstanding == 0);
    jni.perform_return_val = JNI_TRUE;

    /* Missing decor view (peekDecorView == NULL) -> returns false, no leak. */
    jni.peek_decor_returns_null = 1;
    CHECK(!perform_haptic_feedback(&h));
    CHECK(jni.local_refs_outstanding == 0);
    jni.peek_decor_returns_null = 0;

    /* JNI exception during performHapticFeedback -> cleared cleanly, no leak. */
    jni.throw_on_perform = 1;
    CHECK(!perform_haptic_feedback(&h));
    CHECK(jni.exceptions_cleared == 1);
    CHECK(jni.local_refs_outstanding == 0);
    jni.throw_on_perform = 0;

    /* A covered guest view (the Java launcher in front) gets no haptics. */
    {
        int calls_before = jni.perform_calls;
        presenter_set_viewer_visible(false);
        CHECK(!perform_haptic_feedback(&h));
        presenter_set_viewer_visible(true);
        CHECK(perform_haptic_feedback(&h) && jni.perform_calls == calls_before + 1);
    }

    /* LOST_FOCUS disables foreground haptics again. */
    {
        int calls_before = jni.perform_calls;
        on_cmd(&g_app, APP_CMD_LOST_FOCUS);
        CHECK(!perform_haptic_feedback(&h));
        CHECK(jni.perform_calls == calls_before);
    }

    CHECK(jni.attach_count == jni.detach_count);
    test_state_fini();
}

static void test_import_selection(void) {
    extern int64_t test_picker_ticket;
    extern isws_app_t test_picker_app;
    test_state_init(400, 600, false, 0, 0);
    on_cmd(&g_app, APP_CMD_INIT_WINDOW);
    CHECK(document_import_target() < 0);
    g_s.sysinfo.root_available = g_s.sysinfo.probed = true;
    select_app(ISWS_APP_FEATHER);
    CHECK(document_import_target() == ISWS_APP_FEATHER);
    CHECK(!document_import_start(ISWS_APP_AIDOKU)); /* stale accessibility action */
    CHECK(!g_s.import_ticket);
    CHECK(document_import_start(ISWS_APP_FEATHER));
    int64_t ticket = test_picker_ticket;
    CHECK(ticket != 0 && test_picker_app == ISWS_APP_FEATHER && document_import_valid(ticket));
    select_app(ISWS_APP_YATTEE);
    CHECK(!presenter_launch(g_s.selected_app, &g_s.launch_opts));
    CHECK(g_s.selected_app == ISWS_APP_FEATHER && !g_s.launching && document_import_target() < 0);
    CHECK(!presenter_purge_cache(ISWS_APP_FEATHER));
    CHECK(!document_import_start(ISWS_APP_FEATHER));
    CHECK(!document_import_finish(ticket + 1, "stale"));
    g_s.client_fd = 9;
    CHECK(!document_import_valid(ticket));
    g_s.client_fd = -1;
    g_s.storage_pending = 0;
    CHECK(document_import_finish(ticket, "Import cancelled."));
    CHECK(g_s.storage_pending == 1u << ISWS_APP_FEATHER); /* re-measure the imported app */
    CHECK(document_import_start(ISWS_APP_FEATHER));
    CHECK(!document_import_valid(ticket) && !document_import_finish(ticket, "late"));
    g_s.sysinfo.loader_running = true;
    CHECK(!document_import_valid(test_picker_ticket));
    CHECK(document_import_finish(test_picker_ticket, "Guest active"));
    CHECK(!document_import_start(ISWS_APP_FEATHER));
    g_s.sysinfo.loader_running = false;
    on_cmd(&g_app, APP_CMD_DESTROY);
    CHECK(document_import_target() < 0 && !document_import_start(ISWS_APP_FEATHER));
    test_state_fini();
}

/* Exercise the actual HELLO and subscription branches in client_thread. No
 * window is initialized, so a completed handshake produces only READY. */
static bool read_packet(int fd, uint16_t expected, uint8_t *payload, uint32_t size) {
    uint8_t hdr[ISWS_HEADER_SIZE];
    uint16_t type, flags;
    uint32_t len;
    return read_exact(fd, hdr, sizeof(hdr)) == 0 &&
           isws_decode_header(hdr, sizeof(hdr), &type, &flags, &len) == 0 &&
           type == expected && flags == 0 && len == size && read_exact(fd, payload, len) == 0;
}

static void hello_client(int fd) {
    struct timeval timeout = {.tv_sec = 2};
    if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) != 0) abort();

    isws_hello_t hello = {.version = ISWS_VERSION, .width = 1, .height = 1,
                          .stride = 4, .format = ISWS_FORMAT_BGRA8888_PREMUL};
    int memfd = memfd_create("visibility-test", MFD_CLOEXEC);
    if (memfd < 0 || ftruncate(memfd, isws_memfd_size(&hello)) != 0) abort();
    uint8_t msg[ISWS_HEADER_SIZE + ISWS_HELLO_PAYLOAD_SIZE];
    isws_encode_header(msg, ISWS_MSG_HELLO, 0, ISWS_HELLO_PAYLOAD_SIZE);
    isws_encode_hello(msg + ISWS_HEADER_SIZE, ISWS_HELLO_PAYLOAD_SIZE, &hello);
    struct iovec iov = {.iov_base = msg, .iov_len = sizeof(msg)};
    union { struct cmsghdr align; char bytes[CMSG_SPACE(sizeof(int))]; } control = {0};
    struct msghdr mh = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = control.bytes,
                        .msg_controllen = sizeof(control.bytes)};
    struct cmsghdr *c = CMSG_FIRSTHDR(&mh);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    c->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(c), &memfd, sizeof(memfd));
    CHECK(sendmsg(fd, &mh, MSG_NOSIGNAL) == (ssize_t)sizeof(msg));
    close(memfd);

    uint8_t payload[ISWS_READY_PAYLOAD_SIZE];
    isws_ready_t ready;
    CHECK(read_packet(fd, ISWS_MSG_READY, payload, sizeof(payload)) &&
           isws_decode_ready(payload, sizeof(payload), &ready) == 0 &&
           (ready.flags & ISWS_READY_FLAG_VISIBILITY));
}

static int connect_visibility_client(pthread_t *thread) {
    int sockets[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) != 0) abort();
    set_client_fd_locked(sockets[0]);
    if (pthread_create(thread, NULL, client_thread, (void *)(intptr_t)sockets[0]) != 0) abort();
    hello_client(sockets[1]);
    return sockets[1];
}

static void expect_visibility(int fd, uint64_t epoch, uint64_t revision, uint32_t state) {
    isws_visibility_t got;
    uint8_t payload[ISWS_VISIBILITY_PAYLOAD_SIZE];
    CHECK(read_packet(fd, ISWS_MSG_VISIBILITY, payload, sizeof(payload)) &&
          isws_decode_visibility(payload, sizeof(payload), &got) == 0 &&
          got.epoch == epoch && got.revision == revision && got.state == state);
}

static void expect_quiet(int fd) {
    uint8_t byte;
    CHECK(recv(fd, &byte, 1, MSG_DONTWAIT | MSG_PEEK) < 0 && errno == EAGAIN);
}

static void test_activity_visibility(void) {
    pthread_t thread;
    uint8_t subscribe[ISWS_HEADER_SIZE];
    isws_encode_header(subscribe, ISWS_MSG_SUBSCRIBE_VISIBILITY, 0, 0);
    test_state_init(10, 20, false, 0, 0);
    CHECK(g_s.visibility.epoch != 0 && g_s.visibility.revision == 0);
    uint64_t epoch = g_s.visibility.epoch;
    on_cmd(&g_app, APP_CMD_START); /* no client yet */
    on_cmd(&g_app, APP_CMD_RESUME);
    int fd = connect_visibility_client(&thread);
    on_cmd(&g_app, APP_CMD_STOP); /* connected but not subscribed */
    on_cmd(&g_app, APP_CMD_START);
    on_cmd(&g_app, APP_CMD_RESUME);
    expect_quiet(fd);
    CHECK(send_all(fd, subscribe, sizeof(subscribe)) == 0);
    expect_visibility(fd, epoch, 3, ISWS_VISIBILITY_STARTED);
    CHECK(send_all(fd, subscribe, sizeof(subscribe)) == 0); /* duplicate */

    uint8_t info[ISWS_INFO_PAYLOAD_SIZE];
    on_cmd(&g_app, APP_CMD_INIT_WINDOW);
    CHECK(read_packet(fd, ISWS_MSG_INFO, info, sizeof(info)));
    uint8_t payload[ISWS_FOCUS_PAYLOAD_SIZE];
    isws_focus_t focus;
    on_cmd(&g_app, APP_CMD_GAINED_FOCUS);
    CHECK(read_packet(fd, ISWS_MSG_FOCUS, payload, sizeof(payload)) &&
          isws_decode_focus(payload, sizeof(payload), &focus) == 0 && focus.focused == 1);
    on_cmd(&g_app, APP_CMD_LOST_FOCUS);
    CHECK(read_packet(fd, ISWS_MSG_FOCUS, payload, sizeof(payload)) &&
          isws_decode_focus(payload, sizeof(payload), &focus) == 0 && focus.focused == 0);
    on_cmd(&g_app, APP_CMD_PAUSE);
    expect_visibility(fd, epoch, 4, ISWS_VISIBILITY_STOPPED);
    on_cmd(&g_app, APP_CMD_TERM_WINDOW);
    on_cmd(&g_app, APP_CMD_RESUME);
    expect_visibility(fd, epoch, 5, ISWS_VISIBILITY_STARTED);
    presenter_set_viewer_visible(false);
    expect_visibility(fd, epoch, 6, ISWS_VISIBILITY_STOPPED);
    presenter_set_viewer_visible(true);
    expect_visibility(fd, epoch, 7, ISWS_VISIBILITY_STARTED);
    on_cmd(&g_app, APP_CMD_START);
    expect_quiet(fd);
    on_cmd(&g_app, APP_CMD_STOP);
    on_cmd(&g_app, APP_CMD_STOP);
    expect_visibility(fd, epoch, 8, ISWS_VISIBILITY_STOPPED);
    expect_quiet(fd);
    close(fd);
    pthread_join(thread, NULL);

    fd = connect_visibility_client(&thread);
    expect_quiet(fd);
    CHECK(send_all(fd, subscribe, sizeof(subscribe)) == 0);
    expect_visibility(fd, epoch, 8, ISWS_VISIBILITY_STOPPED); /* replay, same revision */
    CHECK(shutdown(fd, SHUT_RD) == 0);
    on_cmd(&g_app, APP_CMD_RESUME); /* failed delivery shuts down the session */
    CHECK(send_all(fd, subscribe, sizeof(subscribe)) == -1 && errno == EPIPE);
    close(fd);
    pthread_join(thread, NULL);
    on_cmd(&g_app, APP_CMD_STOP);
    fd = connect_visibility_client(&thread);
    CHECK(send_all(fd, subscribe, sizeof(subscribe)) == 0);
    expect_visibility(fd, epoch, 10, ISWS_VISIBILITY_STOPPED);
    /* A flagged subscription is a protocol error, even after a valid one. */
    isws_encode_header(subscribe, ISWS_MSG_SUBSCRIBE_VISIBILITY, 1, 0);
    CHECK(send_all(fd, subscribe, sizeof(subscribe)) == 0);
    uint16_t type, flags;
    uint32_t len, code;
    uint8_t error[ISWS_MAX_PAYLOAD];
    int passed_fd;
    CHECK(read_message(fd, &type, &flags, error, &len, &passed_fd) == 0 &&
          type == ISWS_MSG_ERROR && isws_decode_error(error, len, &code, NULL, NULL) == 0 &&
          code == ISWS_ERR_BAD_MESSAGE);
    close(fd);
    pthread_join(thread, NULL);
    test_state_fini();
    test_state_init(10, 20, false, 0, 0); /* new presenter, not just a reconnect */
    CHECK(g_s.visibility.epoch && g_s.visibility.epoch != epoch && !g_s.visibility.revision);
    test_state_fini();
}

static int connect_listener(const char *name) {
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    size_t n = strlen(name);
    memcpy(addr.sun_path + 1, name, n);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0 || connect(fd, (struct sockaddr *)&addr,
                          offsetof(struct sockaddr_un, sun_path) + 1 + n) != 0) abort();
    hello_client(fd);
    return fd;
}

static void test_listener_recreation(void) {
    struct isws_host app = {.mutex = PTHREAD_MUTEX_INITIALIZER};
    char name[64];
    snprintf(name, sizeof(name), "ioswine-presenter-recreate-%ld", (long)getpid());
    uint64_t last_epoch = 0;
    void *last_vsync = NULL;
    alarm(10); /* a lost wakeup in accept, recvmsg or join must fail the test */
    for (int pass = 0; pass < 3; ++pass) {
        pthread_t listener;
        if (!init_server_state(&app) || !start_socket_server(name, &listener)) abort();
        CHECK(g_s.visibility.epoch != last_epoch);
        CHECK(fcntl(g_s.listen_fd, F_GETFD) & FD_CLOEXEC);
        on_cmd(&app, APP_CMD_START);
        if (last_vsync) {
            on_vsync(123, last_vsync);
            CHECK(g_s.last_vsync_ns == 0 && g_s.vsync_running);
        }
        last_epoch = g_s.visibility.epoch;
        last_vsync = g_last_vsync_cookie;
        int fd = -1;
        if (pass > 0) {
            fd = connect_listener(name);
            pthread_mutex_lock(&g_s.lock);
            CHECK(g_s.have_hello && (fcntl(g_s.client_fd, F_GETFD) & FD_CLOEXEC) &&
                  (fcntl(g_s.memfd, F_GETFD) & FD_CLOEXEC));
            pthread_mutex_unlock(&g_s.lock);
            if (pass == 2) {
                int next = connect_listener(name); /* newest renderer still wins */
                char byte;
                CHECK(recv(fd, &byte, 1, 0) == 0);
                close(fd);
                fd = next;
            }
            CHECK(send(fd, "I", 1, MSG_NOSIGNAL) == 1); /* incomplete next header */
        }
        on_cmd(&app, APP_CMD_DESTROY);
        finish_server(&listener);
        CHECK(g_s.app == NULL && g_s.listen_fd == -1 && g_s.client_fd == -1 && g_s.mem == NULL);
        if (fd >= 0) {
            char byte;
            ssize_t count = recv(fd, &byte, 1, 0);
            CHECK(count == 0 || (count < 0 && errno == ECONNRESET));
            close(fd);
        }
    }
    alarm(0);
}

static void test_launch_during_recreation(void) {
    test_state_init(10, 20, false, 0, 0);
    worker_count = 0;
    select_app(ISWS_APP_FEATHER);
    CHECK(presenter_launch(g_s.selected_app, &g_s.launch_opts));
    finish_server(NULL); /* launch.sh is still running */
    CHECK(init_server_state(&g_app));
    CHECK(!presenter_launch(g_s.selected_app, &g_s.launch_opts));
    CHECK(g_s.launching && worker_count == 1 && g_s.selected_app == ISWS_APP_FEATHER);
    workers[0].run(workers[0].arg);
    CHECK(launched_app == ISWS_APP_FEATHER && !memcmp(&launched_opts, &g_s.launch_opts, sizeof(launched_opts)));
    CHECK(!g_s.launching && g_s.probe_requested);
    presenter_refresh(0);
    CHECK(strstr(g_s.launch_failure, "Feather failed (exit 143")); /* not overwritten by refresh */
    test_state_fini();
}

static int probe_count;
static isws_app_t expected_app;
static bool recreate_while_measuring;

static void test_probe(isws_sysinfo_t *out, isws_app_t app) {
    /* Inject a user action during the simulated slow measurement. Drive the
     * real worker loop synchronously so there are no sleeps or timing races. */
    isws_sysinfo_init(out);
    out->storage_app = app;
    out->bundle_kb = 100 + ++probe_count;
    if (probe_count == 1) {
        CHECK(app == ISWS_APP_AIDOKU);
        if (recreate_while_measuring) {
            finish_server(NULL);
            CHECK(init_server_state(&g_app));
            g_s.sysinfo.root_available = true;
            request_sysinfo_refresh();
        } else {
            select_app(ISWS_APP_FEATHER);
            if (expected_app == ISWS_APP_AIDOKU) select_app(ISWS_APP_AIDOKU);
        }
        CHECK(g_s.probe_requested);
    } else {
        CHECK(probe_count == 2 && app == expected_app);
        CHECK(g_s.sysinfo.storage_app == ISWS_APP_COUNT); /* old result never published */
        CHECK(g_s.sysinfo.root_available); /* stale probe did not clobber launcher actions */
        atomic_store(&g_s.running, false);
    }
}

static void test_stale_storage(isws_app_t final_app) {
    test_state_init(400, 600, false, 0, 0);
    g_s.sysinfo.root_available = true;
    g_s.sysinfo.storage_app = ISWS_APP_AIDOKU;
    expected_app = final_app;
    probe_count = 0;
    request_sysinfo_refresh();
    probe_thread(NULL);
    CHECK(g_s.selected_app == final_app && g_s.sysinfo.storage_app == final_app);
    CHECK(g_s.sysinfo.bundle_kb == 102);
    test_state_fini();
}

static bool read_docpicker_reply_pkt(int fd, isws_docpicker_reply_t *out) {
    uint8_t hdr[ISWS_HEADER_SIZE];
    uint8_t payload[ISWS_DOCPICKER_REPLY_MAX_SIZE];
    uint16_t type = 0, flags = 0;
    uint32_t len = 0;
    if (read_exact(fd, hdr, sizeof(hdr)) != 0) return false;
    if (isws_decode_header(hdr, sizeof(hdr), &type, &flags, &len) != 0) return false;
    if (type != ISWS_MSG_DOCPICKER_REPLY || flags != 0 || len > sizeof(payload)) return false;
    if (read_exact(fd, payload, len) != 0) return false;
    return isws_decode_docpicker_reply(payload, len, out) == 0;
}

static void send_docpicker_req_pkt(int fd, uint64_t req_id, uint32_t mode,
                                   uint32_t flags, const char *mime) {
    isws_docpicker_req_t req;
    memset(&req, 0, sizeof(req));
    req.request_id = req_id;
    req.mode = mode;
    req.flags = flags;
    if (mime) {
        size_t ml = strlen(mime);
        req.mime_len = (uint16_t)ml;
        memcpy(req.mime, mime, ml + 1);
    }
    uint8_t msg[ISWS_HEADER_SIZE + ISWS_DOCPICKER_REQ_MAX_SIZE];
    size_t pn = isws_encode_docpicker_req(msg + ISWS_HEADER_SIZE,
                                          ISWS_DOCPICKER_REQ_MAX_SIZE, &req);
    CHECK(pn > 0);
    isws_encode_header(msg, ISWS_MSG_DOCPICKER_REQ, 0, (uint32_t)pn);
    CHECK(send_all(fd, msg, ISWS_HEADER_SIZE + pn) == 0);
}

static void test_guest_docpicker_bridge(void) {
    extern int64_t test_guest_picker_ticket;
    extern isws_app_t test_guest_picker_app;
    extern uint64_t test_guest_picker_req_id;
    extern char test_guest_picker_mime[130];
    extern int test_guest_picker_calls;
    extern bool test_guest_picker_fail;

    ANativeActivity act = {0};
    pthread_t thread;
    isws_docpicker_reply_t rep;

    test_guest_picker_ticket = 0;
    test_guest_picker_app = ISWS_APP_COUNT;
    test_guest_picker_req_id = 0;
    test_guest_picker_mime[0] = '\0';
    test_guest_picker_calls = 0;
    test_guest_picker_fail = false;

    test_state_init(400, 600, false, 0, 0);
    g_app.activity = &act;
    int fd = connect_visibility_client(&thread);

    /* Open-in-place (asCopy:NO) is rejected honestly as UNSUPPORTED without calling Android picker. */
    send_docpicker_req_pkt(fd, 1, ISWS_DOCPICKER_MODE_OPEN, 0, "*/*");
    CHECK(read_docpicker_reply_pkt(fd, &rep));
    CHECK(rep.request_id == 1 && rep.status == ISWS_DOCPICKER_STATUS_UNSUPPORTED &&
          test_guest_picker_calls == 0);

    /* Unidentified peer (launched_app == ISWS_APP_COUNT, client_pid == 0) is rejected with ERROR. */
    send_docpicker_req_pkt(fd, 2, ISWS_DOCPICKER_MODE_IMPORT, 0, "*/*");
    CHECK(read_docpicker_reply_pkt(fd, &rep));
    CHECK(rep.request_id == 2 && rep.status == ISWS_DOCPICKER_STATUS_ERROR &&
          test_guest_picker_calls == 0);

    /* Authenticated active app (Feather): opens Android picker for ISWS_APP_FEATHER. */
    pthread_mutex_lock(&g_s.lock);
    g_s.launched_app = ISWS_APP_FEATHER;
    pthread_mutex_unlock(&g_s.lock);
    send_docpicker_req_pkt(fd, 3, ISWS_DOCPICKER_MODE_IMPORT, 0, "*/*");
    for (int i = 0; i < 200 && test_guest_picker_calls < 1; ++i) usleep(1000);
    CHECK(test_guest_picker_calls == 1 && test_guest_picker_app == ISWS_APP_FEATHER &&
          test_guest_picker_req_id == 3 && strcmp(test_guest_picker_mime, "*/*") == 0);
    int64_t t1 = test_guest_picker_ticket;
    CHECK(t1 != 0 && document_guest_import_valid(t1));

    /* Concurrent request while one is in flight gets ERROR without clobbering active ticket. */
    send_docpicker_req_pkt(fd, 4, ISWS_DOCPICKER_MODE_IMPORT, 0, "*/*");
    CHECK(read_docpicker_reply_pkt(fd, &rep));
    CHECK(rep.request_id == 4 && rep.status == ISWS_DOCPICKER_STATUS_ERROR);
    CHECK(document_guest_import_valid(t1));

    /* Successful completion delivers READONLY OK reply with exact subdir + leaf. */
    CHECK(document_guest_import_finish(t1, ISWS_DOCPICKER_STATUS_OK,
                                       "r0000000000000003", "Feather.ipa", "Imported"));
    CHECK(read_docpicker_reply_pkt(fd, &rep));
    CHECK(rep.request_id == 3 && rep.status == ISWS_DOCPICKER_STATUS_OK &&
          rep.flags == ISWS_DOCPICKER_REPLY_FLAG_READONLY &&
          strcmp(rep.subdir, "r0000000000000003") == 0 &&
          strcmp(rep.leaf, "Feather.ipa") == 0);
    /* Stale ticket finish is ignored. */
    CHECK(!document_guest_import_finish(t1, ISWS_DOCPICKER_STATUS_CANCELLED, NULL, NULL, "stale"));

    /* Cancelled completion delivers CANCELLED reply. */
    send_docpicker_req_pkt(fd, 5, ISWS_DOCPICKER_MODE_IMPORT, 0, "application/zip");
    for (int i = 0; i < 200 && test_guest_picker_calls < 2; ++i) usleep(1000);
    CHECK(test_guest_picker_calls == 2 && test_guest_picker_req_id == 5 &&
          strcmp(test_guest_picker_mime, "application/zip") == 0);
    int64_t t2 = test_guest_picker_ticket;
    CHECK(t2 != t1 && document_guest_import_valid(t2));
    CHECK(document_guest_import_finish(t2, ISWS_DOCPICKER_STATUS_CANCELLED, NULL, NULL, "Cancelled"));
    CHECK(read_docpicker_reply_pkt(fd, &rep));
    CHECK(rep.request_id == 5 && rep.status == ISWS_DOCPICKER_STATUS_CANCELLED &&
          rep.subdir_len == 0 && rep.leaf_len == 0);

    /* Disconnect invalidates an in-flight guest picker ticket. */
    send_docpicker_req_pkt(fd, 6, ISWS_DOCPICKER_MODE_IMPORT, 0, "*/*");
    for (int i = 0; i < 200 && test_guest_picker_calls < 3; ++i) usleep(1000);
    int64_t t3 = test_guest_picker_ticket;
    CHECK(document_guest_import_valid(t3));
    close(fd);
    pthread_join(thread, NULL);
    CHECK(!document_guest_import_valid(t3));
    CHECK(!document_guest_import_finish(t3, ISWS_DOCPICKER_STATUS_OK,
                                        "r0000000000000006", "late.ipa", "late"));

    test_state_fini();
}

static bool read_safari_closed_pkt(int fd, isws_safari_closed_t *out) {
    uint8_t hdr[ISWS_HEADER_SIZE];
    uint8_t payload[ISWS_SAFARI_CLOSED_PAYLOAD_SIZE];
    uint16_t type = 0, flags = 0;
    uint32_t len = 0;
    if (read_exact(fd, hdr, sizeof(hdr)) != 0) return false;
    if (isws_decode_header(hdr, sizeof(hdr), &type, &flags, &len) != 0) return false;
    if (type != ISWS_MSG_SAFARI_CLOSED || flags != 0 || len != sizeof(payload)) return false;
    if (read_exact(fd, payload, len) != 0) return false;
    return isws_decode_safari_closed(payload, len, out) == 0;
}

static void send_safari_open_pkt(int fd, uint64_t req_id, const char *url) {
    isws_safari_open_t req;
    memset(&req, 0, sizeof(req));
    req.request_id = req_id;
    req.flags = 0;
    size_t ulen = strlen(url);
    req.url_len = (uint16_t)ulen;
    memcpy(req.url, url, ulen + 1);
    uint8_t msg[ISWS_HEADER_SIZE + ISWS_SAFARI_OPEN_MAX_SIZE];
    size_t pn = isws_encode_safari_open(msg + ISWS_HEADER_SIZE,
                                        ISWS_SAFARI_OPEN_MAX_SIZE, &req);
    CHECK(pn > 0);
    isws_encode_header(msg, ISWS_MSG_SAFARI_OPEN, 0, (uint32_t)pn);
    CHECK(send_all(fd, msg, ISWS_HEADER_SIZE + pn) == 0);
}

static void send_raw_safari_open(int fd, uint16_t hdr_flags, uint64_t req_id,
                                 const char *raw_url, size_t raw_len) {
    uint8_t msg[ISWS_HEADER_SIZE + ISWS_SAFARI_OPEN_MIN_SIZE + 128];
    CHECK(raw_len <= 128);
    isws_encode_header(msg, ISWS_MSG_SAFARI_OPEN, hdr_flags,
                       (uint32_t)(ISWS_SAFARI_OPEN_MIN_SIZE + raw_len));
    isws_wr_u64le(msg + ISWS_HEADER_SIZE + 0, req_id);
    isws_wr_u32le(msg + ISWS_HEADER_SIZE + 8, 0u);
    isws_wr_u16le(msg + ISWS_HEADER_SIZE + 12, (uint16_t)raw_len);
    memcpy(msg + ISWS_HEADER_SIZE + 14, raw_url, raw_len);
    CHECK(send_all(fd, msg, ISWS_HEADER_SIZE + ISWS_SAFARI_OPEN_MIN_SIZE + raw_len) == 0);
}

static bool read_error_pkt(int fd, uint32_t *code_out) {
    uint8_t hdr[ISWS_HEADER_SIZE];
    uint8_t payload[256];
    uint16_t type = 0, flags = 0;
    uint32_t len = 0;
    if (read_exact(fd, hdr, sizeof(hdr)) != 0) return false;
    if (isws_decode_header(hdr, sizeof(hdr), &type, &flags, &len) != 0) return false;
    if (type != ISWS_MSG_ERROR || len > sizeof(payload)) return false;
    if (read_exact(fd, payload, len) != 0) return false;
    return isws_decode_error(payload, len, code_out, NULL, NULL) == 0;
}

static void test_guest_safari_bridge(void) {
    extern int64_t test_safari_ticket;
    extern uint64_t test_safari_req_id;
    extern char test_safari_url[ISWS_SAFARI_MAX_URL + 1];
    extern int test_safari_calls;
    extern bool test_safari_fail;

    const char *guide = "https://aidoku.app/help/guides/getting-started/#installing-a-source";
    ANativeActivity act = {0};
    pthread_t thread;
    isws_safari_closed_t closed;

    test_safari_ticket = 0;
    test_safari_req_id = 0;
    test_safari_url[0] = '\0';
    test_safari_calls = 0;
    test_safari_fail = false;

    test_state_init(400, 600, false, 0, 0);
    g_app.activity = &act;
    int fd = connect_visibility_client(&thread);

    /* READY must advertise ISWS_READY_FLAG_SAFARI. */
    CHECK((SERVER_READY_FLAGS & ISWS_READY_FLAG_SAFARI) != 0);

    /* Valid https:// URL opens Android Custom Tab without needing launched_app. */
    send_safari_open_pkt(fd, 1, guide);
    for (int i = 0; i < 200 && test_safari_calls < 1; ++i) usleep(1000);
    CHECK(test_safari_calls == 1 && test_safari_req_id == 1 &&
          strcmp(test_safari_url, guide) == 0);
    int64_t t1 = test_safari_ticket;
    CHECK(t1 != 0 && safari_bridge_valid(t1));

    /* Concurrent request while one is in flight gets ERROR without clobbering t1. */
    send_safari_open_pkt(fd, 2, "http://example.com/");
    CHECK(read_safari_closed_pkt(fd, &closed));
    CHECK(closed.request_id == 2 && closed.status == ISWS_SAFARI_STATUS_ERROR);
    CHECK(safari_bridge_valid(t1) && test_safari_calls == 1);

    /* Activity onPostResume finish delivers CLOSED and invalidates ticket. */
    CHECK(safari_bridge_finish(t1, ISWS_SAFARI_STATUS_CLOSED));
    CHECK(read_safari_closed_pkt(fd, &closed));
    CHECK(closed.request_id == 1 && closed.status == ISWS_SAFARI_STATUS_CLOSED);
    CHECK(!safari_bridge_valid(t1));
    CHECK(!safari_bridge_finish(t1, ISWS_SAFARI_STATUS_CLOSED));

    /* JNI launch failure replies UNAVAILABLE immediately. */
    test_safari_fail = true;
    send_safari_open_pkt(fd, 3, "http://example.com/fallback");
    CHECK(read_safari_closed_pkt(fd, &closed));
    CHECK(closed.request_id == 3 && closed.status == ISWS_SAFARI_STATUS_UNAVAILABLE);
    CHECK(test_safari_calls == 2);
    test_safari_fail = false;

    /* Disconnect invalidates an in-flight Safari ticket. */
    send_safari_open_pkt(fd, 4, "https://example.invalid/guide/#section");
    for (int i = 0; i < 200 && test_safari_calls < 3; ++i) usleep(1000);
    int64_t t3 = test_safari_ticket;
    CHECK(safari_bridge_valid(t3));
    close(fd);
    pthread_join(thread, NULL);
    CHECK(!safari_bridge_valid(t3));
    CHECK(!safari_bridge_finish(t3, ISWS_SAFARI_STATUS_CLOSED));

    /* Disallowed raw wire URLs (file://, javascript:, intent://, control chars)
     * must be rejected with ISWS_ERR_BAD_MESSAGE and never invoke JNI. */
    const char *bad_wire[] = {
        "file:///etc/passwd",
        "javascript:alert(1)",
        "intent://scan/#Intent;scheme=zxing;end",
        "content://provider/doc/1",
        "data:text/html,hi",
        "https://example.com/\r\n",
    };
    for (size_t i = 0; i < sizeof(bad_wire) / sizeof(bad_wire[0]); ++i) {
        int calls_before = test_safari_calls;
        uint32_t err_code = 0;
        fd = connect_visibility_client(&thread);
        send_raw_safari_open(fd, 0, 10 + i, bad_wire[i], strlen(bad_wire[i]));
        CHECK(read_error_pkt(fd, &err_code) && err_code == ISWS_ERR_BAD_MESSAGE);
        close(fd);
        pthread_join(thread, NULL);
        CHECK(test_safari_calls == calls_before);
    }

    /* Nonzero header flags on SAFARI_OPEN must also be rejected. */
    {
        int calls_before = test_safari_calls;
        uint32_t err_code = 0;
        fd = connect_visibility_client(&thread);
        send_raw_safari_open(fd, 1, 99, "https://example.com/", 20);
        CHECK(read_error_pkt(fd, &err_code) && err_code == ISWS_ERR_BAD_MESSAGE);
        close(fd);
        pthread_join(thread, NULL);
        CHECK(test_safari_calls == calls_before);
    }

    test_state_fini();
}

static bool read_auth_done_pkt(int fd, isws_auth_done_t *out) {
    uint8_t hdr[ISWS_HEADER_SIZE];
    uint8_t payload[ISWS_AUTH_DONE_MAX_SIZE];
    uint16_t type = 0, flags = 0;
    uint32_t len = 0;
    if (read_exact(fd, hdr, sizeof(hdr)) != 0) return false;
    if (isws_decode_header(hdr, sizeof(hdr), &type, &flags, &len) != 0) return false;
    if (type != ISWS_MSG_AUTH_DONE || flags != 0 || len > sizeof(payload)) return false;
    if (read_exact(fd, payload, len) != 0) return false;
    return isws_decode_auth_done(payload, len, out) == 0;
}

static void send_auth_open_pkt(int fd, uint64_t req_id, uint32_t flags,
                               uint8_t cb_type, const char *url,
                               const char *cb_a, const char *cb_b) {
    isws_auth_open_t req;
    memset(&req, 0, sizeof(req));
    req.request_id = req_id;
    req.flags = flags;
    req.callback_type = cb_type;
    size_t ulen = strlen(url);
    size_t alen = strlen(cb_a);
    size_t blen = cb_b ? strlen(cb_b) : 0;
    req.url_len = (uint16_t)ulen;
    req.callback_a_len = (uint16_t)alen;
    req.callback_b_len = (uint16_t)blen;
    memcpy(req.url, url, ulen + 1);
    memcpy(req.callback_a, cb_a, alen + 1);
    if (blen > 0) memcpy(req.callback_b, cb_b, blen + 1);
    uint8_t msg[ISWS_HEADER_SIZE + ISWS_AUTH_OPEN_MAX_SIZE];
    size_t pn = isws_encode_auth_open(msg + ISWS_HEADER_SIZE, ISWS_AUTH_OPEN_MAX_SIZE, &req);
    CHECK(pn > 0);
    isws_encode_header(msg, ISWS_MSG_AUTH_OPEN, 0, (uint32_t)pn);
    CHECK(send_all(fd, msg, ISWS_HEADER_SIZE + pn) == 0);
}

static void test_guest_auth_bridge(void) {
    extern int64_t test_auth_ticket;
    extern uint64_t test_auth_req_id;
    extern uint32_t test_auth_flags;
    extern uint8_t test_auth_cb_type;
    extern char test_auth_url[ISWS_AUTH_MAX_URL + 1];
    extern char test_auth_cb_a[ISWS_AUTH_MAX_HOST + 1];
    extern char test_auth_cb_b[ISWS_AUTH_MAX_PATH + 1];
    extern int test_auth_calls;
    extern bool test_auth_fail;

    ANativeActivity act = {0};
    pthread_t thread;
    isws_auth_done_t done;
    isws_safari_closed_t closed;

    test_auth_ticket = 0;
    test_auth_req_id = 0;
    test_auth_flags = 0;
    test_auth_cb_type = 0;
    test_auth_url[0] = test_auth_cb_a[0] = test_auth_cb_b[0] = '\0';
    test_auth_calls = 0;
    test_auth_fail = false;

    test_state_init(400, 600, false, 0, 0);
    g_app.activity = &act;
    int fd = connect_visibility_client(&thread);

    CHECK((SERVER_READY_FLAGS & ISWS_READY_FLAG_AUTH_TAB) != 0);

    /* Not foreground (resumed == false): UNAVAILABLE without calling JNI. */
    send_auth_open_pkt(fd, 1, 0, ISWS_AUTH_CALLBACK_CUSTOM_SCHEME,
                       "https://idp.example.com/auth", "myapp", NULL);
    CHECK(read_auth_done_pkt(fd, &done));
    CHECK(done.request_id == 1 && done.status == ISWS_AUTH_STATUS_UNAVAILABLE && done.url_len == 0);
    CHECK(test_auth_calls == 0);

    /* Mark foreground resumed + viewer visible. */
    pthread_mutex_lock(&g_s.lock);
    g_s.resumed = true;
    g_s.viewer_visible = true;
    pthread_mutex_unlock(&g_s.lock);

    /* Custom scheme open + concurrent busy rejection + matched callback delivery. */
    send_auth_open_pkt(fd, 2, ISWS_AUTH_OPEN_FLAG_EPHEMERAL, ISWS_AUTH_CALLBACK_CUSTOM_SCHEME,
                       "https://idp.example.com/auth?s=1", "myapp", NULL);
    for (int i = 0; i < 200 && test_auth_calls < 1; ++i) usleep(1000);
    CHECK(test_auth_calls == 1 && test_auth_req_id == 2 &&
          test_auth_flags == ISWS_AUTH_OPEN_FLAG_EPHEMERAL &&
          test_auth_cb_type == ISWS_AUTH_CALLBACK_CUSTOM_SCHEME &&
          strcmp(test_auth_cb_a, "myapp") == 0 && test_auth_cb_b[0] == '\0');
    int64_t t1 = test_auth_ticket;
    CHECK(t1 != 0 && auth_bridge_valid(t1));

    /* Concurrent AUTH_OPEN and SAFARI_OPEN both get ERROR without clobbering t1. */
    send_auth_open_pkt(fd, 3, 0, ISWS_AUTH_CALLBACK_CUSTOM_SCHEME,
                       "https://idp.example.com/auth2", "myapp", NULL);
    CHECK(read_auth_done_pkt(fd, &done));
    CHECK(done.request_id == 3 && done.status == ISWS_AUTH_STATUS_ERROR && done.url_len == 0);
    send_safari_open_pkt(fd, 4, "https://example.com/");
    CHECK(read_safari_closed_pkt(fd, &closed));
    CHECK(closed.request_id == 4 && closed.status == ISWS_SAFARI_STATUS_ERROR);
    CHECK(auth_bridge_valid(t1) && test_auth_calls == 1);

    /* Matched custom scheme callback delivers OK once. */
    CHECK(auth_bridge_finish(t1, ISWS_AUTH_STATUS_OK, "MYAPP://callback?code=ok"));
    CHECK(read_auth_done_pkt(fd, &done));
    CHECK(done.request_id == 2 && done.status == ISWS_AUTH_STATUS_OK &&
          strcmp(done.url, "MYAPP://callback?code=ok") == 0);
    CHECK(!auth_bridge_valid(t1));
    CHECK(!auth_bridge_finish(t1, ISWS_AUTH_STATUS_OK, "MYAPP://callback?code=ok"));

    /* Server-side callback mismatch protection: OK with wrong host downgraded to ERROR + empty URL. */
    send_auth_open_pkt(fd, 5, 0, ISWS_AUTH_CALLBACK_HTTPS,
                       "https://idp.example.com/auth", "auth.example.com", "/oauth/cb");
    for (int i = 0; i < 200 && test_auth_calls < 2; ++i) usleep(1000);
    CHECK(test_auth_calls == 2 && strcmp(test_auth_cb_a, "auth.example.com") == 0 &&
          strcmp(test_auth_cb_b, "/oauth/cb") == 0);
    int64_t t2 = test_auth_ticket;
    CHECK(auth_bridge_finish(t2, ISWS_AUTH_STATUS_OK, "https://evil.example.com/oauth/cb?code=stolen"));
    CHECK(read_auth_done_pkt(fd, &done));
    CHECK(done.request_id == 5 && done.status == ISWS_AUTH_STATUS_ERROR && done.url_len == 0);

    /* Matched HTTPS callback with trailing slash + query succeeds. */
    send_auth_open_pkt(fd, 6, 0, ISWS_AUTH_CALLBACK_HTTPS,
                       "https://idp.example.com/auth", "auth.example.com", "/oauth/cb");
    for (int i = 0; i < 200 && test_auth_calls < 3; ++i) usleep(1000);
    int64_t t3 = test_auth_ticket;
    CHECK(auth_bridge_finish(t3, ISWS_AUTH_STATUS_OK, "https://AUTH.EXAMPLE.COM/oauth/cb/?code=good"));
    CHECK(read_auth_done_pkt(fd, &done));
    CHECK(done.request_id == 6 && done.status == ISWS_AUTH_STATUS_OK &&
          strcmp(done.url, "https://AUTH.EXAMPLE.COM/oauth/cb/?code=good") == 0);

    /* CANCELED strips any URL and sends empty url_len. */
    send_auth_open_pkt(fd, 7, 0, ISWS_AUTH_CALLBACK_CUSTOM_SCHEME,
                       "https://idp.example.com/auth", "myapp", NULL);
    for (int i = 0; i < 200 && test_auth_calls < 4; ++i) usleep(1000);
    int64_t t4 = test_auth_ticket;
    CHECK(auth_bridge_finish(t4, ISWS_AUTH_STATUS_CANCELED, "myapp://ignored"));
    CHECK(read_auth_done_pkt(fd, &done));
    CHECK(done.request_id == 7 && done.status == ISWS_AUTH_STATUS_CANCELED && done.url_len == 0);

    /* JNI open failure returns UNAVAILABLE immediately. */
    test_auth_fail = true;
    send_auth_open_pkt(fd, 8, 0, ISWS_AUTH_CALLBACK_CUSTOM_SCHEME,
                       "https://idp.example.com/auth", "myapp", NULL);
    CHECK(read_auth_done_pkt(fd, &done));
    CHECK(done.request_id == 8 && done.status == ISWS_AUTH_STATUS_UNAVAILABLE && done.url_len == 0);
    test_auth_fail = false;

    /* Disconnect invalidates in-flight auth ticket. */
    send_auth_open_pkt(fd, 9, 0, ISWS_AUTH_CALLBACK_CUSTOM_SCHEME,
                       "https://idp.example.com/auth", "myapp", NULL);
    for (int i = 0; i < 200 && test_auth_calls < 6; ++i) usleep(1000);
    int64_t t5 = test_auth_ticket;
    uint64_t old_generation = g_s.client_generation;
    CHECK(auth_bridge_valid(t5));
    close(fd);
    pthread_join(thread, NULL);
    CHECK(!auth_bridge_valid(t5));
    CHECK(!auth_bridge_finish(t5, ISWS_AUTH_STATUS_OK, "myapp://late"));

    /* Nonzero header flags on AUTH_OPEN rejected with ISWS_ERR_BAD_MESSAGE. */
    {
        uint8_t msg[ISWS_HEADER_SIZE + ISWS_AUTH_OPEN_MIN_SIZE];
        memset(msg, 0, sizeof(msg));
        isws_encode_header(msg, ISWS_MSG_AUTH_OPEN, 1, ISWS_AUTH_OPEN_MIN_SIZE);
        uint32_t err_code = 0;
        fd = connect_visibility_client(&thread);
        /* Model a delayed sender whose old descriptor number is now current:
         * only the generation can distinguish its recipient. */
        CHECK(g_s.client_generation != old_generation);
        send_auth_done(g_s.client_fd, old_generation, 9, ISWS_AUTH_STATUS_OK, "myapp://late");
        expect_quiet(fd);
        CHECK(send_all(fd, msg, sizeof(msg)) == 0);
        CHECK(read_error_pkt(fd, &err_code) && err_code == ISWS_ERR_BAD_MESSAGE);
        close(fd);
        pthread_join(thread, NULL);
        CHECK(test_auth_calls == 6);
    }

    test_state_fini();
}

static void send_media_pkt(int fd, uint16_t type, uint16_t hdr_flags, const uint8_t *body, size_t len) {
    uint8_t msg[ISWS_HEADER_SIZE + 64];
    CHECK(len <= 64);
    isws_encode_header(msg, type, hdr_flags, (uint32_t)len);
    memcpy(msg + ISWS_HEADER_SIZE, body, len);
    CHECK(send_all(fd, msg, ISWS_HEADER_SIZE + len) == 0);
}

static size_t media_pick_body(uint8_t *out, uint64_t id) {
    photo_message m;
    memset(&m, 0, sizeof(m));
    m.type = ISWS_MSG_PHOTO_PICK_OPEN;
    m.id = id;
    m.filter = PHOTO_BOTH;
    m.limit = 4;
    return photos_encode(&m, out, 64);
}

static bool read_photo_result(int fd, photo_message *out) {
    uint8_t hdr[ISWS_HEADER_SIZE], payload[1024];
    uint16_t type = 0, flags = 0;
    uint32_t len = 0;
    return read_exact(fd, hdr, sizeof(hdr)) == 0 &&
           isws_decode_header(hdr, sizeof(hdr), &type, &flags, &len) == 0 &&
           type == ISWS_MSG_PHOTO_PICK_RESULT && flags == 0 && len <= sizeof(payload) &&
           read_exact(fd, payload, len) == 0 && photos_decode(type, payload, len, out);
}

/* 083: READY advertises the four media bridges; requests reach
 * media_export_bridge.c only for an identified guest, exclude the
 * document picker and Custom Tab flows, and die with the connection. */
static void test_guest_media_bridge(void) {
    extern int test_media_opens;
    extern int64_t test_media_ticket;
    extern isws_app_t test_media_app;
    extern int test_safari_calls;
    ANativeActivity act = {0};
    pthread_t thread;
    uint8_t body[64];
    photo_message res;
    isws_safari_closed_t closed;

    CHECK((SERVER_READY_FLAGS & MEB_READY_FLAGS) == MEB_READY_FLAGS);
    CHECK((SERVER_READY_FLAGS & 0x001e0000u) == 0x001e0000u);
    test_media_opens = 0;
    test_state_init(400, 600, false, 0, 0);
    g_app.activity = &act;
    int fd = connect_visibility_client(&thread);

    /* Unidentified peer: UNAVAILABLE at once, Android never asked. */
    size_t n = media_pick_body(body, 1);
    send_media_pkt(fd, ISWS_MSG_PHOTO_PICK_OPEN, 0, body, n);
    CHECK(read_photo_result(fd, &res) && res.id == 1 && res.status == PHOTO_UNAVAILABLE && res.count == 0);
    CHECK(test_media_opens == 0);

    pthread_mutex_lock(&g_s.lock);
    g_s.launched_app = ISWS_APP_YATTEE;
    pthread_mutex_unlock(&g_s.lock);
    n = media_pick_body(body, 2);
    send_media_pkt(fd, ISWS_MSG_PHOTO_PICK_OPEN, 0, body, n);
    for (int i = 0; i < 200 && test_media_opens < 1; ++i) usleep(1000);
    int64_t t1 = test_media_ticket;
    CHECK(test_media_opens == 1 && test_media_app == ISWS_APP_YATTEE && meb_valid(t1) && meb_busy());

    /* The Activity hosts one Android flow at a time. */
    int safari_before = test_safari_calls;
    send_safari_open_pkt(fd, 3, "https://example.com/");
    CHECK(read_safari_closed_pkt(fd, &closed));
    CHECK(closed.request_id == 3 && closed.status == ISWS_SAFARI_STATUS_ERROR && test_safari_calls == safari_before);

    CHECK(meb_finish_photo_pick(t1, PHOTO_CANCEL, 0, NULL));
    CHECK(read_photo_result(fd, &res) && res.id == 2 && res.status == PHOTO_CANCEL);
    CHECK(!meb_finish_photo_pick(t1, PHOTO_CANCEL, 0, NULL) && !meb_busy());

    /* Disconnect invalidates the in-flight ticket. */
    n = media_pick_body(body, 4);
    send_media_pkt(fd, ISWS_MSG_PHOTO_PICK_OPEN, 0, body, n);
    for (int i = 0; i < 200 && test_media_opens < 2; ++i) usleep(1000);
    int64_t t2 = test_media_ticket;
    CHECK(t2 > t1 && meb_valid(t2));
    close(fd);
    pthread_join(thread, NULL);
    CHECK(!meb_valid(t2) && !meb_busy());
    CHECK(!meb_finish_photo_pick(t2, PHOTO_CANCEL, 0, NULL));

    /* Malformed body or header flags: ERROR and disconnect, no Android call. */
    for (int variant = 0; variant < 2; ++variant) {
        uint32_t code = 0;
        fd = connect_visibility_client(&thread);
        n = media_pick_body(body, 5);
        if (variant == 0) body[8] = 2; /* unknown version */
        send_media_pkt(fd, ISWS_MSG_PHOTO_PICK_OPEN, variant == 1 ? 1 : 0, body, n);
        CHECK(read_error_pkt(fd, &code) && code == ISWS_ERR_BAD_MESSAGE);
        close(fd);
        pthread_join(thread, NULL);
        CHECK(test_media_opens == 2);
    }
    test_state_fini();
}

/* ------------------------------------------------------------------ */
/* JNI-facing entry points: viewer cover, input, vsync, state snapshot  */
/* ------------------------------------------------------------------ */

static int listener_calls;
static void count_listener(void) { ++listener_calls; }

static bool read_touch_pkt(int fd, isws_touch_t *out) {
    uint8_t payload[ISWS_TOUCH_PAYLOAD_SIZE];
    return read_packet(fd, ISWS_MSG_TOUCH, payload, sizeof(payload)) &&
           isws_decode_touch(payload, sizeof(payload), out) == 0;
}

static bool read_focus_pkt(int fd, uint32_t *focused) {
    uint8_t payload[ISWS_FOCUS_PAYLOAD_SIZE];
    isws_focus_t f;
    if (!read_packet(fd, ISWS_MSG_FOCUS, payload, sizeof(payload)) ||
        isws_decode_focus(payload, sizeof(payload), &f) != 0) return false;
    *focused = f.focused;
    return true;
}

static ti_motion_t one_pointer(uint32_t id, float x, float y) {
    ti_motion_t m;
    memset(&m, 0, sizeof(m));
    m.pointer_count = 1;
    m.pointers[0] = (ti_pointer_t){id, x, y, 1.0f};
    return m;
}

/* The SurfaceView pixels are the window pixels: a tap in the letterboxed
 * guest maps exactly like INFO says, and covering the view cancels it. */
static void test_viewer_input(void) {
    test_state_init(400, 600, true, 200, 400);
    g_s.viewer_visible = false; /* launcher still covers the first guest */
    g_app.insets_exact = true;
    g_app.contentRect = (ARect){0, 0, 400, 600};
    int sockets[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    struct timeval timeout = {.tv_sec = 2};
    CHECK(setsockopt(sockets[1], SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0);
    set_client_fd_locked(sockets[0]);
    on_cmd(&g_app, APP_CMD_INIT_WINDOW);
    uint8_t info[ISWS_INFO_PAYLOAD_SIZE];
    CHECK(read_packet(sockets[1], ISWS_MSG_INFO, info, sizeof(info)));
    /* HELLO established geometry while not resumed. The first usable target
     * has no previous scene to invalidate. Neither does a CPU-only pause. */
    on_cmd(&g_app, APP_CMD_RESUME);
    expect_quiet(sockets[1]);
    presenter_set_viewer_visible(true); /* first HELLO-triggered reveal */
    expect_quiet(sockets[1]);
    on_cmd(&g_app, APP_CMD_PAUSE);
    on_cmd(&g_app, APP_CMD_RESUME);
    expect_quiet(sockets[1]);
    on_cmd(&g_app, APP_CMD_RESUME);
    expect_quiet(sockets[1]);
    int32_t x0, y0, x1, y1;
    isws_dest_rect(&g_s.mapping, &x0, &y0, &x1, &y1);
    CHECK(x0 == 50 && y0 == 0 && x1 == 350 && y1 == 600); /* 300x600, no gesture strip */

    ti_motion_t m = one_pointer(7, 200.0f, 300.0f);
    m.timestamp_ns = 1000000000;
    CHECK(presenter_motion(AMOTION_EVENT_ACTION_DOWN, &m));
    isws_touch_t t;
    CHECK(read_touch_pkt(sockets[1], &t) && t.action == ISWS_TOUCH_DOWN && t.x == 100.0f && t.y == 200.0f &&
          t.pointer_count == 1 && t.timestamp_ns == 1000000000);
    m.pointers[0].x = 230.0f;
    m.history_count = 1;
    m.hist_x[0][0] = 215.0f;
    m.hist_y[0][0] = 300.0f;
    m.hist_time_ns[0] = 1004000000;
    m.timestamp_ns = 1008000000;
    CHECK(presenter_motion(AMOTION_EVENT_ACTION_MOVE, &m));
    CHECK(read_touch_pkt(sockets[1], &t) && t.action == ISWS_TOUCH_MOVE && t.x == 110.0f && t.timestamp_ns == 1004000000);
    CHECK(read_touch_pkt(sockets[1], &t) && t.action == ISWS_TOUCH_MOVE && t.x == 120.0f && t.timestamp_ns == 1008000000);
    /* A second finger arrives as POINTER_DOWN with its index in the action. */
    m.pointer_count = 2;
    m.history_count = 0;
    m.pointers[1] = (ti_pointer_t){9, 80.0f, 60.0f, 1.0f};
    CHECK(presenter_motion(AMOTION_EVENT_ACTION_POINTER_DOWN | (1 << AMOTION_EVENT_ACTION_POINTER_INDEX_SHIFT), &m));
    CHECK(read_touch_pkt(sockets[1], &t) && t.action == ISWS_TOUCH_DOWN && t.pointer_count == 2 &&
          t.x == 20.0f && t.y == 40.0f);

    g_s.focused = true;
    listener_calls = 0;
    presenter_set_listener(count_listener);
    presenter_set_viewer_visible(false);
    CHECK(listener_calls == 1);
    CHECK(read_touch_pkt(sockets[1], &t) && t.action == ISWS_TOUCH_CANCEL);
    CHECK(read_touch_pkt(sockets[1], &t) && t.action == ISWS_TOUCH_CANCEL);
    uint32_t focused = 9;
    CHECK(read_focus_pkt(sockets[1], &focused) && focused == 0);
    presenter_set_viewer_visible(false); /* idempotent */
    CHECK(listener_calls == 1);
    m = one_pointer(7, 200.0f, 300.0f);
    CHECK(!presenter_motion(AMOTION_EVENT_ACTION_DOWN, &m)); /* covered: nothing reaches the guest */
    CHECK(!presenter_key(AKEYCODE_BACK, AKEY_EVENT_ACTION_DOWN, 0));
    on_cmd(&g_app, APP_CMD_LOST_FOCUS);
    on_cmd(&g_app, APP_CMD_GAINED_FOCUS);
    expect_quiet(sockets[1]);
    presenter_set_viewer_visible(true);
    CHECK(read_focus_pkt(sockets[1], &focused) && focused == 1);
    presenter_set_viewer_visible(true);
    expect_quiet(sockets[1]);

    /* The Android queue hands off a 20 ms tap in two immediate callbacks. */
    m.timestamp_ns = 2000000000;
    CHECK(presenter_motion(AMOTION_EVENT_ACTION_DOWN, &m));
    CHECK(read_touch_pkt(sockets[1], &t) && t.action == ISWS_TOUCH_DOWN && t.timestamp_ns == 2000000000);
    m.timestamp_ns += 20000000;
    CHECK(presenter_motion(AMOTION_EVENT_ACTION_UP, &m));
    CHECK(read_touch_pkt(sockets[1], &t) && t.action == ISWS_TOUCH_UP && t.timestamp_ns == 2020000000);

    /* Back goes to the guest; volume stays with Android. */
    uint8_t key[ISWS_KEY_PAYLOAD_SIZE];
    isws_key_t k;
    CHECK(presenter_key(AKEYCODE_BACK, AKEY_EVENT_ACTION_DOWN, 0));
    CHECK(read_packet(sockets[1], ISWS_MSG_KEY, key, sizeof(key)) &&
          isws_decode_key(key, sizeof(key), &k) == 0 && k.keycode == ISWS_KEY_BACK &&
          k.action == ISWS_KEY_ACTION_DOWN);
    CHECK(presenter_key(AKEYCODE_BACK, AKEY_EVENT_ACTION_UP, 0));
    CHECK(read_packet(sockets[1], ISWS_MSG_KEY, key, sizeof(key)) &&
          isws_decode_key(key, sizeof(key), &k) == 0 && k.action == ISWS_KEY_ACTION_UP);
    CHECK(!presenter_key(AKEYCODE_VOLUME_UP, AKEY_EVENT_ACTION_DOWN, 0));
    CHECK(presenter_key(AKEYCODE_DEL, AKEY_EVENT_ACTION_DOWN, 0));
    CHECK(read_packet(sockets[1], ISWS_MSG_KEY, key, sizeof(key)) &&
          isws_decode_key(key, sizeof(key), &k) == 0 && k.keycode == AKEYCODE_DEL);
    expect_quiet(sockets[1]);
    presenter_set_listener(NULL);

    g_s.client_fd = -1;
    close(sockets[0]);
    close(sockets[1]);
    test_state_fini();
}

/* A frame callback is posted once per started Activity, never twice;
 * a stale callback queued before STOP->START must neither reschedule itself
 * nor clear the new cycle's vsync_running. */
static void test_vsync_gating(void) {
    extern int test_vsync_posts;
    test_state_init(10, 20, false, 0, 0);
    test_vsync_posts = 0;
    g_last_vsync_cookie = NULL;
    on_cmd(&g_app, APP_CMD_START);
    void *c1 = g_last_vsync_cookie;
    uint64_t gen1 = g_s.vsync_gen;
    on_cmd(&g_app, APP_CMD_START);
    CHECK(test_vsync_posts == 1 && g_s.vsync_running && c1 == (void *)(uintptr_t)gen1 && g_s.vsync_gen == gen1);
    on_vsync(1000, c1); /* reposts itself */
    CHECK(test_vsync_posts == 2 && g_s.last_vsync_ns == 1000 && g_last_vsync_cookie == c1);
    on_cmd(&g_app, APP_CMD_STOP);
    CHECK(!g_s.vsync_running && g_s.vsync_gen > gen1);
    on_vsync(2000, c1); /* the posted one retires */
    CHECK(test_vsync_posts == 2 && g_s.last_vsync_ns == 1000 && !g_s.vsync_running);

    /* STOP -> START before queued callback fires: deduplicated via vsync_gen. */
    on_cmd(&g_app, APP_CMD_START);
    void *c2 = g_last_vsync_cookie;
    uint64_t gen2 = g_s.vsync_gen;
    CHECK(test_vsync_posts == 3 && g_s.vsync_running && gen2 > gen1 && c2 != c1);
    on_cmd(&g_app, APP_CMD_STOP);
    on_cmd(&g_app, APP_CMD_START);
    void *c3 = g_last_vsync_cookie;
    uint64_t gen3 = g_s.vsync_gen;
    CHECK(test_vsync_posts == 4 && g_s.vsync_running && gen3 > gen2 && c3 != c2);
    /* Stale callback from before STOP arrives during the new START cycle. */
    on_vsync(3000, c2);
    CHECK(test_vsync_posts == 4 && g_s.last_vsync_ns == 1000 && g_s.vsync_running);
    /* Current cycle's callback still runs and reschedules normally. */
    on_vsync(4000, c3);
    CHECK(test_vsync_posts == 5 && g_s.last_vsync_ns == 4000 && g_s.vsync_running && g_last_vsync_cookie == c3);
    test_state_fini();
}

/* Geometry change while a finger is held down emits CANCEL and suppresses
 * subsequent MOVEs for that pointer ID until physical UP/CANCEL, while keeping
 * first-entry from black sidebars working. */
static void test_geometry_change_suppresses_ghost_down(void) {
    test_state_init(400, 600, true, 200, 400);
    g_s.resumed = true;
    g_app.insets_exact = true;
    g_app.contentRect = (ARect){0, 0, 400, 600};
    int sockets[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    struct timeval timeout = {.tv_sec = 2};
    CHECK(setsockopt(sockets[1], SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0);
    set_client_fd_locked(sockets[0]);
    on_cmd(&g_app, APP_CMD_INIT_WINDOW);
    uint8_t info[ISWS_INFO_PAYLOAD_SIZE];
    CHECK(read_packet(sockets[1], ISWS_MSG_INFO, info, sizeof(info)));

    /* Hold finger id=7 down inside guest rect [50, 350) x [0, 600). */
    ti_motion_t m = one_pointer(7, 200.0f, 300.0f);
    m.timestamp_ns = 1000000;
    CHECK(presenter_motion(AMOTION_EVENT_ACTION_DOWN, &m));
    isws_touch_t t;
    CHECK(read_touch_pkt(sockets[1], &t) && t.action == ISWS_TOUCH_DOWN && t.pointer_count == 1);

    /* Rotate/resize to 600x400 while finger 7 stays down -> new dest [200, 400) x [0, 400). */
    test_window_resize(g_win, 600, 400);
    g_cfg->orientation = ACONFIGURATION_ORIENTATION_LAND;
    g_app.contentRect = (ARect){0, 0, 600, 400};
    on_cmd(&g_app, APP_CMD_CONFIG_CHANGED);
    CHECK(read_packet(sockets[1], ISWS_MSG_INFO, info, sizeof(info)));

    /* Subsequent MOVE (with history) inside new guest rect emits CANCEL once, NO ghost DOWN. */
    uint32_t canceled_moves_before = g_ti_mapper.stats.dropped_canceled_move;
    m = one_pointer(7, 300.0f, 200.0f);
    m.history_count = 1;
    m.hist_x[0][0] = 280.0f;
    m.hist_y[0][0] = 200.0f;
    m.hist_time_ns[0] = 1008000;
    m.timestamp_ns = 1016000;
    CHECK(presenter_motion(AMOTION_EVENT_ACTION_MOVE, &m));
    CHECK(read_touch_pkt(sockets[1], &t) && t.action == ISWS_TOUCH_CANCEL);
    expect_quiet(sockets[1]);
    CHECK(g_ti_mapper.stats.dropped_canceled_move == canceled_moves_before + 2);
    CHECK(ti_mapper_active_count(&g_ti_mapper) == 0);

    /* A follow-up inset change while id=7 is still held keeps id=7 suppressed. */
    g_app.contentRect = (ARect){0, 0, 560, 400};
    on_cmd(&g_app, APP_CMD_CONTENT_RECT_CHANGED);
    CHECK(read_packet(sockets[1], ISWS_MSG_INFO, info, sizeof(info)));
    m = one_pointer(7, 290.0f, 210.0f);
    m.timestamp_ns = 1032000;
    CHECK(presenter_motion(AMOTION_EVENT_ACTION_MOVE, &m));
    expect_quiet(sockets[1]);

    /* While id=7 remains canceled, a second finger id=9 sliding in from the left black
     * sidebar still starts a fresh DOWN on first entry! */
    m.pointer_count = 2;
    m.pointers[0] = (ti_pointer_t){7, 290.0f, 210.0f, 1.0f};
    m.pointers[1] = (ti_pointer_t){9, 10.0f, 200.0f, 1.0f}; /* outside left pillarbox */
    m.timestamp_ns = 1040000;
    CHECK(presenter_motion(AMOTION_EVENT_ACTION_POINTER_DOWN | (1 << AMOTION_EVENT_ACTION_POINTER_INDEX_SHIFT), &m));
    expect_quiet(sockets[1]);
    m.pointers[1].x = 280.0f; /* enters guest rect */
    m.timestamp_ns = 1048000;
    CHECK(presenter_motion(AMOTION_EVENT_ACTION_MOVE, &m));
    CHECK(read_touch_pkt(sockets[1], &t) && t.action == ISWS_TOUCH_DOWN && t.pointer_count == 1);
    expect_quiet(sockets[1]);
    m.timestamp_ns = 1056000;
    CHECK(presenter_motion(AMOTION_EVENT_ACTION_POINTER_UP | (1 << AMOTION_EVENT_ACTION_POINTER_INDEX_SHIFT), &m));
    CHECK(read_touch_pkt(sockets[1], &t) && t.action == ISWS_TOUCH_UP && t.pointer_count == 1);

    /* Physical UP for id=7 clears its canceled state without emitting a spurious UP. */
    m = one_pointer(7, 290.0f, 210.0f);
    m.timestamp_ns = 1064000;
    CHECK(presenter_motion(AMOTION_EVENT_ACTION_UP, &m));
    expect_quiet(sockets[1]);

    /* Now id=7 can slide in from the black sidebar and synthesize DOWN as normal. */
    m = one_pointer(7, 10.0f, 200.0f);
    m.timestamp_ns = 1072000;
    CHECK(presenter_motion(AMOTION_EVENT_ACTION_DOWN, &m));
    expect_quiet(sockets[1]);
    m.pointers[0].x = 280.0f;
    m.timestamp_ns = 1080000;
    CHECK(presenter_motion(AMOTION_EVENT_ACTION_MOVE, &m));
    CHECK(read_touch_pkt(sockets[1], &t) && t.action == ISWS_TOUCH_DOWN && t.pointer_count == 1);
    m.timestamp_ns = 1088000;
    CHECK(presenter_motion(AMOTION_EVENT_ACTION_UP, &m));
    CHECK(read_touch_pkt(sockets[1], &t) && t.action == ISWS_TOUCH_UP && t.pointer_count == 1);

    /* Physical ACTION_CANCEL also clears canceled IDs when no active slot remains. */
    m = one_pointer(11, 280.0f, 200.0f);
    m.timestamp_ns = 2000000;
    CHECK(presenter_motion(AMOTION_EVENT_ACTION_DOWN, &m));
    CHECK(read_touch_pkt(sockets[1], &t) && t.action == ISWS_TOUCH_DOWN);
    g_app.contentRect = (ARect){0, 0, 600, 400};
    on_cmd(&g_app, APP_CMD_CONTENT_RECT_CHANGED);
    CHECK(read_packet(sockets[1], ISWS_MSG_INFO, info, sizeof(info)));
    m.pointers[0].x = 300.0f;
    m.timestamp_ns = 2008000;
    CHECK(presenter_motion(AMOTION_EVENT_ACTION_MOVE, &m));
    CHECK(read_touch_pkt(sockets[1], &t) && t.action == ISWS_TOUCH_CANCEL);
    expect_quiet(sockets[1]);
    m.timestamp_ns = 2016000;
    CHECK(presenter_motion(AMOTION_EVENT_ACTION_CANCEL, &m));
    expect_quiet(sockets[1]);
    /* Next sidebar slide-in for id=11 works immediately. */
    m.pointers[0].x = 300.0f;
    m.timestamp_ns = 2024000;
    CHECK(presenter_motion(AMOTION_EVENT_ACTION_MOVE, &m));
    CHECK(read_touch_pkt(sockets[1], &t) && t.action == ISWS_TOUCH_DOWN);
    m.timestamp_ns = 2032000;
    CHECK(presenter_motion(AMOTION_EVENT_ACTION_UP, &m));
    CHECK(read_touch_pkt(sockets[1], &t) && t.action == ISWS_TOUCH_UP);

    g_s.client_fd = -1;
    close(sockets[0]);
    close(sockets[1]);
    test_state_fini();
}

/* Reader-thread disconnect bumps touch_session_gen without touching g_ti_mapper;
 * the UI thread resets g_ti_mapper lazily before processing input for the next session. */
static void test_touch_session_gen_reset(void) {
    test_state_init(400, 600, true, 200, 400);
    g_s.resumed = true;
    g_app.insets_exact = true;
    g_app.contentRect = (ARect){0, 0, 400, 600};
    int s1[2], s2[2], s3[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, s1) == 0);
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, s2) == 0);
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, s3) == 0);
    struct timeval timeout = {.tv_sec = 2};
    CHECK(setsockopt(s1[1], SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0);
    CHECK(setsockopt(s2[1], SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0);
    CHECK(setsockopt(s3[1], SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0);

    set_client_fd_locked(s1[0]);
    on_cmd(&g_app, APP_CMD_INIT_WINDOW);
    uint8_t info[ISWS_INFO_PAYLOAD_SIZE];
    CHECK(read_packet(s1[1], ISWS_MSG_INFO, info, sizeof(info)));

    ti_motion_t m = one_pointer(7, 200.0f, 300.0f);
    m.timestamp_ns = 1000000;
    CHECK(presenter_motion(AMOTION_EVENT_ACTION_DOWN, &m));
    isws_touch_t t;
    CHECK(read_touch_pkt(s1[1], &t) && t.action == ISWS_TOUCH_DOWN);
    CHECK(ti_mapper_active_count(&g_ti_mapper) == 1 && g_ti_local_gen == g_s.touch_session_gen);

    /* Reader-thread reset bumps touch_session_gen without mutating g_ti_mapper directly. */
    uint64_t gen_before = g_s.touch_session_gen;
    pthread_mutex_lock(&g_s.draw_lock);
    pthread_mutex_lock(&g_s.lock);
    reset_session_locked();
    pthread_mutex_unlock(&g_s.lock);
    pthread_mutex_unlock(&g_s.draw_lock);
    CHECK(g_s.touch_session_gen == gen_before + 1);
    CHECK(ti_mapper_active_count(&g_ti_mapper) == 1 && g_ti_local_gen == gen_before);

    /* New session with DIFFERENT client aspect ratio (no stale CANCEL leaked to s2!). */
    pthread_mutex_lock(&g_s.lock);
    set_client_fd_locked(s2[0]);
    g_s.have_hello = true;
    g_s.hello.version = ISWS_VERSION;
    g_s.hello.width = 400;
    g_s.hello.height = 400;
    g_s.hello.stride = 400 * 4u;
    g_s.hello.format = ISWS_FORMAT_BGRA8888_PREMUL;
    refresh_mapping_locked(NULL, NULL);
    pthread_mutex_unlock(&g_s.lock);

    /* UI thread observes local_gen != touch_session_gen and resets before handling UP. */
    m.timestamp_ns = 1020000;
    CHECK(presenter_motion(AMOTION_EVENT_ACTION_UP, &m));
    expect_quiet(s2[1]);
    CHECK(ti_mapper_active_count(&g_ti_mapper) == 0 && g_ti_local_gen == g_s.touch_session_gen);

    /* Fresh DOWN on session 2 starts cleanly at slot 0, pointer_count 1. */
    m = one_pointer(3, 200.0f, 300.0f);
    m.timestamp_ns = 1040000;
    CHECK(presenter_motion(AMOTION_EVENT_ACTION_DOWN, &m));
    CHECK(read_touch_pkt(s2[1], &t) && t.action == ISWS_TOUCH_DOWN && t.pointer_id == 0 && t.pointer_count == 1);

    /* Disconnect session 2 while finger 3 is down, connect session 3, and cover viewer:
     * cancel_touches() must also sync touch_session_gen and never leak CANCEL to session 3. */
    pthread_mutex_lock(&g_s.draw_lock);
    pthread_mutex_lock(&g_s.lock);
    reset_session_locked();
    set_client_fd_locked(s3[0]);
    g_s.have_hello = true;
    g_s.hello.version = ISWS_VERSION;
    g_s.hello.width = 200;
    g_s.hello.height = 400;
    g_s.hello.stride = 200 * 4u;
    g_s.hello.format = ISWS_FORMAT_BGRA8888_PREMUL;
    refresh_mapping_locked(NULL, NULL);
    pthread_mutex_unlock(&g_s.lock);
    pthread_mutex_unlock(&g_s.draw_lock);

    presenter_set_viewer_visible(false);
    expect_quiet(s3[1]);
    CHECK(ti_mapper_active_count(&g_ti_mapper) == 0 && g_ti_local_gen == g_s.touch_session_gen);

    g_s.client_fd = -1;
    close(s1[0]); close(s1[1]);
    close(s2[0]); close(s2[1]);
    close(s3[0]); close(s3[1]);
    test_state_fini();
}

/* A structural check of the ASCII JSON: strings closed, braces balanced. */
static bool json_shape_ok(const char *json) {
    int depth = 0;
    bool in_string = false;
    for (const char *p = json; *p; ++p) {
        unsigned char c = (unsigned char)*p;
        if (c < 0x20 || c > 0x7e) return false;
        if (in_string) {
            if (c == '\\') {
                if (!p[1]) return false;
                ++p;
            } else if (c == '"') {
                in_string = false;
            }
        } else if (c == '"') {
            in_string = true;
        } else if (c == '{' || c == '[') {
            ++depth;
        } else if (c == '}' || c == ']') {
            if (--depth < 0) return false;
        }
    }
    return !in_string && depth == 0;
}

static void test_state_json(void) {
    char json[32768];
    test_state_init(400, 600, true, 200, 400);
    g_app.insets_exact = true;
    g_app.contentRect = (ARect){0, 0, 400, 600};
    on_cmd(&g_app, APP_CMD_INIT_WINDOW);
    on_cmd(&g_app, APP_CMD_RESUME);
    g_s.client_pid = 4242;
    g_s.launched_app = ISWS_APP_FEATHER;
    g_s.launching = true;
    g_s.launch_opts = (isws_launch_opts_t){.renderer = ISWS_RENDERER_GPU, .screen = ISWS_SCREEN_1440X3200,
                                           .credits = 2, .playback = true, .clipboard = true};
    g_s.have_launch_opts = true;
    g_s.sysinfo.probed = g_s.sysinfo.root_available = true;
    snprintf(g_s.sysinfo.selinux, sizeof(g_s.sysinfo.selinux), "Permissive");
    memset(g_s.sysinfo.gpu_selected, 'a', 64);
    g_s.sysinfo.staged_count = 1;
    snprintf(g_s.sysinfo.staged[0], sizeof(g_s.sysinfo.staged[0]), "Other \"Quoted\".app");
    snprintf(g_s.sysinfo.last_settings, sizeof(g_s.sysinfo.last_settings),
             "renderer=gpu screen=default credits=2 glass=0 trustd=0 playback=1");
    g_s.sysinfo.last_playback_ready = true;
    g_s.sysinfo.last_clipboard_ready = true;
    g_s.sysinfo.clipboard_guest_pid = 4242;
    g_s.sysinfo.launch_sh_running = g_s.sysinfo.trustd_running = g_s.sysinfo.metal_helper_running = true;
    g_s.sysinfo.launch_sh_pid = 31;
    g_s.sysinfo.trustd_pid = 32;
    /* Raw bytes from last-run.log or a provider name: UTF-8, controls, junk. */
    snprintf(g_s.status_msg, sizeof(g_s.status_msg), "Copied \xe2\x80\x9c" "book\xe2\x80\x9d \xf0\x9f\x93\x9a\t\xff\xc0\x80 ok");
    g_s.storage[ISWS_APP_YATTEE] = (app_storage_t){true, 2048, 512, 64};
    g_s.shared_runtime_kb = 999;
    size_t n = presenter_state_json(json, sizeof(json));
    CHECK(n > 0 && n == strlen(json) && json_shape_ok(json));
    CHECK(strstr(json, "\"schema\":1"));
    CHECK(strstr(json, "\"viewerVisible\":true"));
    CHECK(strstr(json, "\"mapping\":{\"valid\":true,\"x\":50,\"y\":0,\"w\":300,\"h\":600,\"scale\":1.50"));
    CHECK(strstr(json, "\"session\":{\"connected\":false,\"hello\":true,\"pid\":4242,\"app\":\"feather\",\"appName\":\"Feather\""));
    CHECK(strstr(json, "\"launch\":{\"known\":true,\"renderer\":\"gpu\",\"screen\":\"1440x3200@4\",\"credits\":2,"
                       "\"liquidGlass\":false,\"trustd\":false,\"yatteePlayback\":true,\"clipboard\":true}"));
    CHECK(strstr(json, "\"status\":\"Copied \\u201cbook\\u201d \\ud83d\\udcda\\u0009\\ufffd\\ufffd\\ufffd ok\""));
    CHECK(strstr(json, "\"selinux\":\"Permissive\""));
    CHECK(strstr(json, "\"launchShRunning\":true,\"launchShPid\":31"));
    CHECK(strstr(json, "\"trustdRunning\":true,\"trustdPid\":32,\"metalHelperRunning\":true"));
    CHECK(strstr(json, "\"staged\":[\"Other \\\"Quoted\\\".app\"]"));
    CHECK(strstr(json, "\"playbackReady\":true,\"playbackFailed\":false,\"clipboardReady\":true"));
    CHECK(strstr(json, "\"clipboardEligible\":true"));
    CHECK(strstr(json, "\"sharedKb\":999"));
    CHECK(strstr(json, "{\"app\":\"yattee\",\"name\":\"Yattee\",\"measured\":true,\"pending\":false,"
                       "\"bundleKb\":2048,\"privateKb\":512,\"purgeableKb\":64}"));
    CHECK(strstr(json, "{\"app\":\"aidoku\",\"name\":\"Aidoku\",\"measured\":false,\"pending\":false,\"bundleKb\":-1"));
    const char *sample = getenv("ISWS_STATE_SAMPLE");
    if (sample) {
        FILE *f = fopen(sample, "w");
        CHECK(f && fputs(json, f) >= 0 && fclose(f) == 0);
    }
    CHECK(presenter_state_json(json, 64) == 0 && json[0] == '\0'); /* never truncated JSON */
    g_s.sysinfo.clipboard_guest_pid = 41; /* previous launch; never expose the board to its successor */
    CHECK(presenter_state_json(json, sizeof(json)) && strstr(json, "\"clipboardEligible\":false"));

    snprintf(g_s.sysinfo.log_tail, sizeof(g_s.sysinfo.log_tail), "line \"1\"\n\x1b[31mred\x1b[0m");
    n = presenter_log_json(json, sizeof(json));
    CHECK(n > 0 && json_shape_ok(json));
    CHECK(strstr(json, "\"tail\":\"line \\\"1\\\"\\u000a\\u001b[31mred\\u001b[0m\""));
    g_s.mem = NULL;
    test_state_fini();
}

/* Edge to edge (PresenterActivity): the SurfaceView fills the screen under
 * translucent bars. The iPhone frame is top-aligned so its own 59 pt status
 * strip sits under Android's status bar; the letterbox slack goes below the
 * home indicator, and touch mapping stays exact on the moved rectangle. */
static void test_edge_to_edge_placement(void) {
    int32_t x0, y0, x1, y1;
    float x, y;
    test_state_init(1080, 2400, true, 1179, 2556);
    g_app.insets_exact = true;
    g_app.contentRect = (ARect){0, 0, 1080, 2400};
    on_cmd(&g_app, APP_CMD_INIT_WINDOW);
    isws_dest_rect(&g_s.mapping, &x0, &y0, &x1, &y1);
    CHECK(x0 == 0 && x1 == 1080 && y0 == 29 && y1 == 2370); /* legacy host: centred */

    g_app.edge_to_edge = true;
    g_app.bars_top = 110;
    g_app.bars_bottom = 63;
    on_cmd(&g_app, APP_CMD_CONTENT_RECT_CHANGED);
    isws_dest_rect(&g_s.mapping, &x0, &y0, &x1, &y1);
    CHECK(x0 == 0 && x1 == 1080 && y0 == 0 && y1 == 2341);
    CHECK(g_s.mapping.offset_y == 0.0f);
    CHECK(isws_screen_to_client(&g_s.mapping, 540, 0, &x, &y) == 0 && y == 0.0f);
    CHECK(isws_screen_to_client(&g_s.mapping, 540, 2340, &x, &y) == 0 && y > 2554.0f);
    CHECK(isws_screen_to_client(&g_s.mapping, 540, 2341, &x, &y) == -1);
    float sx, sy;
    isws_client_to_screen(&g_s.mapping, 589.5f, 177.0f, &sx, &sy); /* 59 pt: bottom of the guest strip */
    CHECK(sy > 110.0f && sy < 170.0f);

    /* A status bar taller than the guest's top safe area pushes the frame
     * down, at most by the slack. */
    g_app.bars_top = 200;
    g_app.bars_bottom = 100;
    on_cmd(&g_app, APP_CMD_CONTENT_RECT_CHANGED);
    isws_dest_rect(&g_s.mapping, NULL, &y0, NULL, &y1);
    CHECK(y0 == 37 && y1 == 2378);
    g_app.bars_top = 400;
    on_cmd(&g_app, APP_CMD_CONTENT_RECT_CHANGED);
    isws_dest_rect(&g_s.mapping, NULL, &y0, NULL, &y1);
    CHECK(y0 == 58 && y1 == 2399);

    /* A navigation bar taller than slack + home indicator: no room either way. */
    g_app.bars_top = 0;
    g_app.bars_bottom = 300;
    on_cmd(&g_app, APP_CMD_CONTENT_RECT_CHANGED);
    isws_dest_rect(&g_s.mapping, NULL, &y0, NULL, NULL);
    CHECK(y0 == 0);

    /* Landscape windows keep the centred fit. */
    g_app.bars_top = 110;
    g_app.bars_bottom = 63;
    test_window_resize(g_win, 2400, 1080);
    g_app.contentRect = (ARect){0, 0, 2400, 1080};
    on_cmd(&g_app, APP_CMD_WINDOW_RESIZED);
    isws_dest_rect(&g_s.mapping, &x0, &y0, &x1, &y1);
    CHECK(y0 == 0 && y1 == 1080 && x0 > 0 && 2400 - x1 - x0 <= 1);
    test_state_fini();
}

static void send_status_bar_pkt(int fd, uint32_t style, uint32_t flags) {
    uint8_t msg[ISWS_HEADER_SIZE + ISWS_STATUS_BAR_PAYLOAD_SIZE];
    isws_status_bar_t m = {style, flags};
    isws_encode_header(msg, ISWS_MSG_STATUS_BAR, 0, ISWS_STATUS_BAR_PAYLOAD_SIZE);
    CHECK(isws_encode_status_bar(msg + ISWS_HEADER_SIZE, ISWS_STATUS_BAR_PAYLOAD_SIZE, &m) ==
          ISWS_STATUS_BAR_PAYLOAD_SIZE);
    CHECK(send_all(fd, msg, sizeof(msg)) == 0);
}

static bool status_bar_is(uint32_t style, uint32_t flags) {
    for (int i = 0; i < 500; ++i) {
        pthread_mutex_lock(&g_s.lock);
        bool ok = g_s.status_bar_style == style && g_s.status_bar_flags == flags;
        pthread_mutex_unlock(&g_s.lock);
        if (ok) return true;
        usleep(1000);
    }
    return false;
}

/* The guest reports its status bar style; the state JSON carries it to the
 * Activity, and a malformed report ends the session like any bad message. */
static void test_guest_status_bar(void) {
    pthread_t thread;
    char json[32768];
    test_state_init(400, 600, false, 0, 0);
    CHECK((SERVER_READY_FLAGS & ISWS_READY_FLAG_STATUS_BAR) != 0);
    int fd = connect_visibility_client(&thread);
    CHECK(presenter_state_json(json, sizeof(json)) && strstr(json, "\"statusBar\":\"\",\"statusBarHidden\":false"));
    send_status_bar_pkt(fd, ISWS_STATUS_BAR_LIGHT_CONTENT, 0);
    CHECK(status_bar_is(ISWS_STATUS_BAR_LIGHT_CONTENT, 0));
    CHECK(presenter_state_json(json, sizeof(json)) && strstr(json, "\"statusBar\":\"light\",\"statusBarHidden\":false"));
    send_status_bar_pkt(fd, ISWS_STATUS_BAR_DARK_CONTENT, ISWS_STATUS_BAR_FLAG_HIDDEN);
    CHECK(status_bar_is(ISWS_STATUS_BAR_DARK_CONTENT, ISWS_STATUS_BAR_FLAG_HIDDEN));
    CHECK(presenter_state_json(json, sizeof(json)) && strstr(json, "\"statusBar\":\"dark\",\"statusBarHidden\":true"));
    for (int i = 0; i < 500 && !test_log_contains("guest status bar: dark hidden"); ++i) usleep(1000);
    CHECK(test_log_contains("guest status bar: dark hidden")); /* logged after the state update */
    uint8_t bad[ISWS_HEADER_SIZE + ISWS_STATUS_BAR_PAYLOAD_SIZE] = {0};
    isws_encode_header(bad, ISWS_MSG_STATUS_BAR, 0, ISWS_STATUS_BAR_PAYLOAD_SIZE);
    CHECK(send_all(fd, bad, sizeof(bad)) == 0);
    pthread_join(thread, NULL);
    CHECK(status_bar_is(0, 0)); /* the session reset forgets the guest's bar */
    close(fd);
    test_state_fini();
}

int main(void) {
    test_edge_to_edge_placement();
    test_guest_status_bar();
    test_listener_recreation();
    test_launch_during_recreation();
    test_activity_visibility();
    test_guest_docpicker_bridge();
    test_guest_safari_bridge();
    test_guest_auth_bridge();
    test_guest_media_bridge();
    test_stale_storage(ISWS_APP_FEATHER);
    test_stale_storage(ISWS_APP_AIDOKU);
    recreate_while_measuring = true;
    test_stale_storage(ISWS_APP_AIDOKU);
    test_import_selection();
    test_side_bar_with_resized_buffer();
    test_config_changed_revalidates();
    test_window_resized_revalidates();
    test_resize_launcher_no_hello();
    test_resize_no_window();
    test_bottom_gesture_area();
    test_pick_and_launch(true);
    test_pick_and_launch(false);
    test_purge_cache();
    test_stop_retry();
    test_server_haptics_jni();
    test_viewer_input();
    test_geometry_change_suppresses_ghost_down();
    test_touch_session_gen_reset();
    test_vsync_gating();
    test_state_json();
    CHECK(g_unlock_post_calls > 0);
    printf("test_server_resize: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
