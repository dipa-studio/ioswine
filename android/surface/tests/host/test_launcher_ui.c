/*
 * Host unit test for android/surface/src/server/sysinfo.c and ui.c.
 */
#define _GNU_SOURCE /* popen, mkdtemp, symlink for the icon fixture */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "font8x16.h"
#include "sysinfo.h"
#include "session_process.h"
#include "ui.h"

static int g_checks = 0;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        exit(1); \
    } \
} while (0)

static void test_formatters(void) {
    char buf[64];
    isws_fmt_kb(-1, buf, sizeof(buf));
    CHECK(strcmp(buf, "-") == 0);
    isws_fmt_kb(512, buf, sizeof(buf));
    CHECK(strcmp(buf, "512 KB") == 0);
    isws_fmt_kb(2048, buf, sizeof(buf));
    CHECK(strcmp(buf, "2.0 MB") == 0);
    isws_fmt_kb(2LL * 1024 * 1024, buf, sizeof(buf));
    CHECK(strcmp(buf, "2.00 GB") == 0);

    isws_fmt_bytes(-1, buf, sizeof(buf));
    CHECK(strcmp(buf, "-") == 0);
    isws_fmt_bytes(500, buf, sizeof(buf));
    CHECK(strcmp(buf, "500 B") == 0);
    isws_fmt_bytes(4096, buf, sizeof(buf));
    CHECK(strcmp(buf, "4.0 KB") == 0);

    isws_fmt_duration(-1, buf, sizeof(buf));
    CHECK(strcmp(buf, "-") == 0);
    isws_fmt_duration(42, buf, sizeof(buf));
    CHECK(strcmp(buf, "42s") == 0);
    isws_fmt_duration(125, buf, sizeof(buf));
    CHECK(strcmp(buf, "2m 05s") == 0);
    isws_fmt_duration(3720, buf, sizeof(buf));
    CHECK(strcmp(buf, "1h 02m") == 0);

    isws_fmt_epoch(0, buf, sizeof(buf));
    CHECK(strcmp(buf, "-") == 0);
    isws_fmt_epoch(1700000000, buf, sizeof(buf));
    CHECK(strlen(buf) == 16 && buf[4] == '-' && buf[10] == ' ');
}

static void test_sysinfo_parse(void) {
    isws_sysinfo_t sys;
    isws_sysinfo_parse_probe(&sys, NULL);
    CHECK(sys.probed);
    CHECK(!sys.root_available);
    CHECK(strcmp(sys.selinux, "unknown") == 0);
    CHECK(sys.storage_app == ISWS_APP_COUNT && sys.bundle_kb == -1);
    CHECK(sys.persistent_kb == -1 && sys.purgeable_kb == -1 && sys.shared_runtime_kb == -1);

    const char *sample =
        "ROOT=1\n"
        "SELINUX=Enforcing\n"
        "DU_TOTAL=6400000\n"
        "DU_root=12000\n"
        "DU_dsc=6200000\n"
        "DU_Aidoku.app=45000\n"
        "DU_home=1800\n"
        "DF_DATA=/dev/block/dm-5 234567890 120000000 114567890 52% /data\n"
        "FILE_ioswine-loader=245760 1700000000 abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789\n"
        "FILE_libsystem_kernel.dylib=512000 1700000100 1111222233334444555566667777888899990000aaaabbbbccccddddeeeeffff\n"
        "PID=\n"
        "===RELEASE_BEGIN===\n"
        "version: v0.1-42-g1234abc\n"
        "date: 2026-11-17T20:00:00+01:00\n"
        "===RELEASE_END===\n"
        "===LOG_META_BEGIN===\n"
        "=== ioswine launch start=1700000200 app=yattee ===\n"
        "stats: presented=321 dropped=0\n"
        "FATAL: SIGSEGV at 0xdeadbeef\n"
        "=== ioswine launch exit=139 duration=17s ===\n"
        "===LOG_META_END===\n"
        "===LOG_TAIL_BEGIN===\n"
        "boot ok\n"
        "FATAL: SIGSEGV at 0xdeadbeef\n"
        "===LOG_TAIL_END===\n";

    isws_sysinfo_parse_probe(&sys, sample);
    CHECK(sys.root_available);
    CHECK(strcmp(sys.selinux, "Enforcing") == 0);
    /* Old whole-device/legacy-Aidoku counters cannot be attributed to an app. */
    CHECK(sys.bundle_kb == -1 && sys.storage_app == ISWS_APP_COUNT);
    CHECK(sys.data_total_kb == 234567890);
    CHECK(sys.data_avail_kb == 114567890);
    CHECK(sys.loader_info.exists && sys.loader_info.size_bytes == 245760);
    CHECK(strncmp(sys.loader_info.sha256, "abcdef012345", 12) == 0);
    CHECK(sys.dylib_info.exists && sys.dylib_info.size_bytes == 512000);
    CHECK(!sys.loader_running);
    CHECK(strstr(sys.release_txt, "v0.1-42-g1234abc") != NULL);
    CHECK(sys.has_last_run);
    CHECK(sys.last_exit_code == 139);
    CHECK(sys.last_duration_s == 17);
    CHECK(sys.last_frames == 321);
    CHECK(strstr(sys.last_crash, "SIGSEGV") != NULL);
    CHECK(strstr(sys.log_tail, "boot ok") != NULL);
    CHECK(sys.gpu_selected[0] == '\0' && sys.staged_count == 0 && sys.last_settings[0] == '\0');
    CHECK(strcmp(sys.last_app, "yattee") == 0);
}

/* The presenter Status tab: runtime candidate, staged bundles, the
 * launch.sh settings line and a log tail that keeps the newest lines. */
static void test_sysinfo_runtime(void) {
    static char sample[24576];
    char *p = sample;
    p += sprintf(p, "ROOT=1\nPID=4321\n"
                    "GPU_SELECTED=0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\n"
                    "APPS=Aidoku.app/Feather.app/My App.app/.hidden.app/bad\"q.app/notabundle/Yattee.app/\n"
                    "===LOG_META_BEGIN===\n"
                    "settings: renderer=gpu screen=1080x2400@3 credits=2 glass=0 trustd=1 playback=1;$(x)\n"
                    "classic GPU scanout requested; presenter_uid=1010123 candidate=0123 credits=2\n"
                    "trustd broker active; app=aidoku daemon_uid=282 daemon_pid=7 sock=/x\n"
                    "Yattee playback helpers ready (GLES + AAudio)\n"
                    "Clipboard Sync guest pid=4321\n[clipboard] listener ready=1\n"
                    "===LOG_META_END===\n===LOG_TAIL_BEGIN===\n");
    for (int i = 0; i < 400; ++i) p += sprintf(p, "tail line %03d %s\n", i, "0123456789012345678901234567890123456789");
    sprintf(p, "===LOG_TAIL_END===\n");
    isws_sysinfo_t sys;
    isws_sysinfo_parse_probe(&sys, sample);
    CHECK(sys.loader_running && sys.loader_pid == 4321);
    CHECK(strcmp(sys.gpu_selected, "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef") == 0);
    CHECK(sys.staged_count == 3);
    CHECK(!strcmp(sys.staged[0], "Aidoku.app") && !strcmp(sys.staged[1], "Feather.app") &&
          !strcmp(sys.staged[2], "Yattee.app"));
    CHECK(strcmp(sys.last_settings, "renderer=gpu screen=1080x2400@3 credits=2 glass=0 trustd=1 playback=1x") == 0);
    CHECK(sys.last_gpu_session && sys.last_trustd_active && sys.last_playback_ready && !sys.last_playback_failed);
    CHECK(sys.last_clipboard_ready && sys.clipboard_guest_pid == 4321);
    size_t len = strlen(sys.log_tail);
    CHECK(len < sizeof(sys.log_tail) && len > sizeof(sys.log_tail) - 64);
    CHECK(strncmp(sys.log_tail, "tail line ", 10) == 0); /* whole lines only */
    CHECK(strstr(sys.log_tail, "tail line 399 ") && !strstr(sys.log_tail, "tail line 000 "));
    CHECK(sys.log_tail[len - 1] == '9');

    isws_sysinfo_parse_probe(&sys, "ROOT=1\nGPU_SELECTED=0123\nGPU_SELECTED=$(touch x)\n"
                                   "===LOG_META_BEGIN===\nAAudio helper did not start; see last-run.log\n"
                                   "Clipboard Sync guest pid=4321foo\n[clipboard] listener ready=0\n===LOG_META_END===\n");
    CHECK(sys.gpu_selected[0] == '\0' && sys.last_playback_failed && !sys.last_playback_ready && !sys.last_clipboard_ready);
    CHECK(sys.clipboard_guest_pid == 0);

    /* Production emits one record per name. The aggregate size here exceeds
     * the old single 1024-byte probe line as well as the old eight slots. */
    p = sample;
    char name[ISWS_BUNDLE_NAME_MAX + 1];
    memset(name, 'x', sizeof(name));
    memcpy(name + ISWS_BUNDLE_NAME_MAX - 4, ".app", 5);
    for (int i = 0; i < 12; ++i) {
        name[0] = (char)('A' + i);
        p += sprintf(p, "APPS=%s/\n", name);
    }
    strcpy(p, "===LOG_META_BEGIN===\n=== ioswine launch start=1 app=bundle-aida64 ===\n===LOG_META_END===\n");
    isws_sysinfo_parse_probe(&sys, sample);
    CHECK(sys.staged_count == 12 && !strcmp(sys.last_app, "bundle-aida64"));
    for (int i = 0; i < 12; ++i) {
        name[0] = (char)('A' + i);
        CHECK(!strcmp(sys.staged[i], name));
    }
}

static void test_launch_settings(void) {
    isws_launch_opts_t o;
    isws_launch_opts_default(&o);
    CHECK(isws_launch_opts_valid(&o) && o.renderer == ISWS_RENDERER_GPU && o.screen == ISWS_SCREEN_1440X3200 &&
          o.credits == 1 && !o.liquid_glass && !o.trustd && !o.playback);
    CHECK(strcmp(isws_renderer_name(ISWS_RENDERER_CPU), "cpu") == 0 && !isws_renderer_name(ISWS_RENDERER_COUNT));
    CHECK(strcmp(isws_screen_name(ISWS_SCREEN_1080X2400), "1080x2400@3") == 0 && !isws_screen_name(ISWS_SCREEN_COUNT));
    char cmd[640];
    CHECK(isws_format_launch_cmd(ISWS_APP_YATTEE, &o, cmd, sizeof(cmd)));
    CHECK(strstr(cmd, "; export IOSWINE_RENDERER=gpu IOSWINE_SCREEN=1440x3200@4 IOSWINE_SCANOUT_CREDITS=1 "
                      "IOSWINE_LIQUID_GLASS=0 IOSWINE_TRUSTD=0 IOSWINE_YATTEE_PLAYBACK=0 IOSWINE_CLIPBOARD_BRIDGE=0; "
                      "exec " ISWS_LAUNCH_SCRIPT " yattee") != NULL);
    CHECK(strncmp(cmd, "if [ ! -x " ISWS_LAUNCH_SCRIPT " ]; then ", 10 + strlen(ISWS_LAUNCH_SCRIPT) + 9) == 0);
    o = (isws_launch_opts_t){.renderer = ISWS_RENDERER_CPU, .screen = ISWS_SCREEN_1080X2400, .credits = 2,
                             .liquid_glass = true, .trustd = true, .playback = true};
    CHECK(isws_format_launch_cmd(ISWS_APP_FEATHER, &o, cmd, sizeof(cmd)));
    const char *exported = strstr(cmd, "export ");
    CHECK(exported && strcmp(exported, "export IOSWINE_RENDERER=cpu IOSWINE_SCREEN=1080x2400@3 "
                                       "IOSWINE_SCANOUT_CREDITS=2 IOSWINE_LIQUID_GLASS=1 IOSWINE_TRUSTD=1 "
                                        "IOSWINE_YATTEE_PLAYBACK=1 IOSWINE_CLIPBOARD_BRIDGE=0; exec " ISWS_LAUNCH_SCRIPT " feather") == 0);
    /* Only fixed table entries reach the shell. */
    for (const char *c = exported; *c; ++c)
        CHECK(*c != '`' && *c != '\\' && *c != '|' && *c != '&' && *c != '(' && *c != '$' && *c != '\'');
    isws_launch_opts_t bad = o;
    bad.clipboard = true;
    CHECK(!isws_format_launch_cmd(ISWS_APP_FEATHER, &bad, cmd, sizeof(cmd)));
    bad.renderer = ISWS_RENDERER_GPU;
    CHECK(isws_format_launch_cmd(ISWS_APP_FEATHER, &bad, cmd, sizeof(cmd)) && strstr(cmd, "IOSWINE_CLIPBOARD_BRIDGE=1;"));
    bad = o;
    bad.credits = 0;
    CHECK(!isws_launch_opts_valid(&bad) && !isws_format_launch_cmd(ISWS_APP_FEATHER, &bad, cmd, sizeof(cmd)) && !cmd[0]);
    bad = o;
    bad.credits = 3;
    CHECK(!isws_format_launch_cmd(ISWS_APP_FEATHER, &bad, cmd, sizeof(cmd)));
    bad = o;
    bad.renderer = (isws_renderer_t)2;
    CHECK(!isws_format_launch_cmd(ISWS_APP_FEATHER, &bad, cmd, sizeof(cmd)));
    bad = o;
    bad.screen = (isws_screen_t)-1;
    CHECK(!isws_format_launch_cmd(ISWS_APP_FEATHER, &bad, cmd, sizeof(cmd)));
    CHECK(!isws_format_launch_cmd(ISWS_APP_COUNT, &o, cmd, sizeof(cmd)));
    CHECK(!isws_format_launch_cmd(ISWS_APP_AIDOKU, NULL, cmd, sizeof(cmd)));
    CHECK(!isws_format_launch_cmd(ISWS_APP_AIDOKU, &o, cmd, 64) && !cmd[0]); /* never a truncated command */
    CHECK(strcmp(isws_app_key(ISWS_APP_AIDOKU), "aidoku") == 0 && !isws_app_key(ISWS_APP_COUNT));
}

static void test_app_commands(void) {
    const char *names[] = {"Aidoku", "Yattee", "Feather"};
    const char *commands[] = {"exec " ISWS_LAUNCH_SCRIPT " aidoku",
                              "exec " ISWS_LAUNCH_SCRIPT " yattee",
                              "exec " ISWS_LAUNCH_SCRIPT " feather"};
    CHECK(ISWS_APP_AIDOKU == 0);
    CHECK(ISWS_APP_COUNT == sizeof(commands) / sizeof(commands[0]));
    for (int i = 0; i < ISWS_APP_COUNT; i++) {
        CHECK(strcmp(isws_app_name(i), names[i]) == 0);
        const char *exec = strstr(isws_launch_cmd(i), "exec ");
        CHECK(exec && strcmp(exec, commands[i]) == 0);
    }
    CHECK(!isws_launch_cmd((isws_app_t)-1));
    CHECK(!isws_launch_cmd(ISWS_APP_COUNT));
}

static ui_action_t hit_center(const ui_layout_t *lay, ui_rect_t r) {
    return ui_hit_test_launcher(lay, UI_VIEW_LAUNCHER, r.x + r.w / 2, r.y + r.h / 2);
}

/* Compare actual pixels above the app picker, including on a short landscape
 * surface. A hidden counter or an amount clipped off the right edge fails. */
static void test_storage_rows(uint32_t *buf, int32_t w, int32_t h, int32_t stride,
                              ui_launcher_state_t *st, isws_sysinfo_t *sys, int32_t picker_y) {
    size_t bytes = (size_t)picker_y * stride * sizeof(*buf);
    uint32_t *snapshot = malloc(bytes);
    CHECK(snapshot != NULL);
    memcpy(snapshot, buf, bytes);
    int64_t *rows[] = {&sys->bundle_kb, &sys->persistent_kb, &sys->purgeable_kb,
                       &sys->shared_runtime_kb, &sys->data_avail_kb};
    for (size_t i = 0; i < sizeof(rows) / sizeof(*rows); ++i) {
        int64_t original = *rows[i];
        *rows[i] = -1;
        ui_draw_launcher(buf, w, h, stride, st, NULL);
        CHECK(memcmp(snapshot, buf, bytes) != 0);
        *rows[i] = original;
    }

    sys->storage_app = ISWS_APP_FEATHER; /* older selection's numbers */
    ui_draw_launcher(buf, w, h, stride, st, NULL);
    memcpy(snapshot, buf, bytes);
    sys->storage_app = st->selected_app;
    isws_sysinfo_t saved = *sys;
    sys->bundle_kb = sys->persistent_kb = sys->purgeable_kb = -1;
    ui_draw_launcher(buf, w, h, stride, st, NULL);
    CHECK(memcmp(snapshot, buf, bytes) == 0);
    *sys = saved;
    ui_draw_launcher(buf, w, h, stride, st, NULL);
    free(snapshot);
}

static void test_launcher_draw_and_hit(int32_t w, int32_t h, int32_t stride) {
    uint32_t *buf = calloc((size_t)stride * (size_t)h, sizeof(uint32_t));
    CHECK(buf != NULL);

    /* Put sentinel in stride padding beyond w. */
    if (stride > w) {
        for (int32_t y = 0; y < h; y++) {
            buf[(size_t)y * (size_t)stride + (size_t)w] = 0xCAFEBABEu;
        }
    }

    isws_sysinfo_t sys;
    isws_sysinfo_init(&sys);
    sys.probed = true;
    sys.root_available = true;
    snprintf(sys.selinux, sizeof(sys.selinux), "Enforcing");
    sys.storage_app = ISWS_APP_AIDOKU;
    sys.bundle_kb = 45000;
    sys.persistent_kb = 512;
    sys.purgeable_kb = 0;
    sys.shared_runtime_kb = 6000000;
    sys.data_avail_kb = 100000000;
    sys.data_total_kb = 200000000;

    ui_launcher_state_t st = {
        .sys = &sys,
        .view = UI_VIEW_LAUNCHER,
        .bottom_inset_px = 64,
        .launching = false,
        .stopping = false,
        .status_msg = "Ready",
        .have_session_stats = true,
        .last_session_frames = 120,
        .last_session_dropped = 1,
        .last_session_duration_s = 12,
    };
    ui_layout_t lay;
    ui_draw_launcher(buf, w, h, stride, &st, &lay);
    test_storage_rows(buf, w, h, stride, &st, &sys, lay.btn_app[0].y);

    /* Stride sentinel untouched. */
    if (stride > w) {
        for (int32_t y = 0; y < h; y++) {
            CHECK(buf[(size_t)y * (size_t)stride + (size_t)w] == 0xCAFEBABEu);
        }
    }

    /* Buttons inside screen bounds and hittable. */
    CHECK(lay.btn_primary.w > 0 && lay.btn_primary.h > 0);
    CHECK(lay.btn_primary.x >= 0 && lay.btn_primary.x + lay.btn_primary.w <= w);
    CHECK(lay.btn_primary.y >= 0 && lay.btn_primary.y + lay.btn_primary.h <= h);

    CHECK(ui_hit_test_launcher(&lay, UI_VIEW_LAUNCHER,
                               (float)(lay.btn_primary.x + lay.btn_primary.w / 2),
                               (float)(lay.btn_primary.y + lay.btn_primary.h / 2)) == UI_ACT_LAUNCH);
    CHECK(ui_hit_test_launcher(&lay, UI_VIEW_LAUNCHER,
                               (float)(lay.btn_refresh.x + lay.btn_refresh.w / 2),
                               (float)(lay.btn_refresh.y + lay.btn_refresh.h / 2)) == UI_ACT_REFRESH);
    CHECK(ui_hit_test_launcher(&lay, UI_VIEW_LAUNCHER,
                               (float)(lay.btn_log.x + lay.btn_log.w / 2),
                               (float)(lay.btn_log.y + lay.btn_log.h / 2)) == UI_ACT_VIEW_LOG);
    CHECK(ui_hit_test_launcher(&lay, UI_VIEW_LAUNCHER, 0.0f, 0.0f) == UI_ACT_NONE);
    CHECK(lay.btn_log.y + lay.btn_log.h <= h - st.bottom_inset_px);
    CHECK(hit_center(&lay, lay.btn_import) == UI_ACT_IMPORT);
    CHECK(lay.btn_import.x > lay.btn_primary.x + lay.btn_primary.w && lay.btn_import.y >= 0);
    CHECK(lay.btn_import.y + lay.btn_import.h < lay.btn_log.y);
    CHECK(lay.btn_import.y + lay.btn_import.h <= h - st.bottom_inset_px);
    CHECK(ui_hit_test_launcher(&lay, UI_VIEW_LAUNCHER, w / 2, h - 1) == UI_ACT_NONE);

    ui_rect_t picker = lay.btn_app[ISWS_APP_YATTEE];
    for (int i = 0; i < ISWS_APP_COUNT; i++) {
        ui_rect_t r = lay.btn_app[i];
        CHECK(r.x >= 0 && r.x + r.w <= w && r.y >= 0 && r.y + r.h < lay.btn_primary.y);
        CHECK(hit_center(&lay, r) == (ui_action_t)(UI_ACT_SELECT_FIRST + i));
        CHECK(ui_hit_test_launcher(&lay, UI_VIEW_LAUNCHER, r.x + r.w, r.y + r.h / 2) == UI_ACT_NONE);
    }
    /* Changing the selection changes both its highlight and the primary label. */
    size_t picker_px = (size_t)(picker.y + picker.h / 2) * stride + picker.x + 1;
    uint32_t old_color = buf[picker_px];
    size_t start = (size_t)lay.btn_primary.y * stride;
    size_t bytes = (size_t)lay.btn_primary.h * stride * sizeof(*buf);
    void *old_primary = malloc(bytes);
    CHECK(old_primary != NULL);
    memcpy(old_primary, buf + start, bytes);
    st.selected_app = ISWS_APP_YATTEE;
    ui_draw_launcher(buf, w, h, stride, &st, &lay);
    CHECK(buf[picker_px] != old_color);
    CHECK(memcmp(buf + start, old_primary, bytes) != 0);
    free(old_primary);

    /* A double tap on Launch cannot stop a loader that has not started. */
    st.launching = true;
    ui_draw_launcher(buf, w, h, stride, &st, &lay);
    CHECK(lay.btn_import.w == 0);
    CHECK(hit_center(&lay, lay.btn_primary) == UI_ACT_NONE);
    CHECK(hit_center(&lay, picker) == UI_ACT_NONE);
    st.launching = false;
    sys.loader_running = true;
    ui_draw_launcher(buf, w, h, stride, &st, &lay);
    CHECK(hit_center(&lay, lay.btn_primary) == UI_ACT_STOP);
    CHECK(lay.btn_import.w == 0);
    CHECK(hit_center(&lay, picker) == UI_ACT_NONE);
    sys.loader_running = false;
    st.stopping = true;
    ui_draw_launcher(buf, w, h, stride, &st, &lay);
    CHECK(lay.btn_import.w == 0);
    CHECK(hit_center(&lay, lay.btn_primary) == UI_ACT_NONE);
    CHECK(hit_center(&lay, picker) == UI_ACT_NONE);

    /* Log view buttons. */
    st.stopping = false;
    st.importing = true;
    ui_draw_launcher(buf, w, h, stride, &st, &lay);
    CHECK(lay.btn_app[0].w == 0 && lay.btn_import.w == 0 && lay.primary_action == UI_ACT_NONE);
    CHECK(hit_center(&lay, lay.btn_log) == UI_ACT_VIEW_LOG && hit_center(&lay, lay.btn_refresh) == UI_ACT_REFRESH);
    st.importing = false;
    st.view = UI_VIEW_LOG;
    ui_draw_launcher(buf, w, h, stride, &st, &lay);
    CHECK(ui_hit_test_launcher(&lay, UI_VIEW_LOG,
                               (float)(lay.btn_log_back.x + lay.btn_log_back.w / 2),
                               (float)(lay.btn_log_back.y + lay.btn_log_back.h / 2)) == UI_ACT_LOG_BACK);
    CHECK(ui_hit_test_launcher(&lay, UI_VIEW_LOG,
                               (float)(lay.btn_refresh.x + lay.btn_refresh.w / 2),
                               (float)(lay.btn_refresh.y + lay.btn_refresh.h / 2)) == UI_ACT_REFRESH);

    free(buf);
}

static void test_overlay_draw_and_hit(void) {
    int32_t w = 1080, h = 2400, stride = 1088;
    uint32_t *buf = malloc((size_t)stride * (size_t)h * sizeof(uint32_t));
    CHECK(buf != NULL);
    for (int32_t y = 0; y < h; y++) {
        for (int32_t x = 0; x < stride; x++) {
            buf[(size_t)y * (size_t)stride + (size_t)x] = 0xFF102030u;
        }
    }

    ui_overlay_state_t ov = {
        .fps = 59.8,
        .frames_presented = 1234,
        .frames_dropped = 2,
        .touches_sent = 55,
        .uptime_s = 90,
        .client_pid = 4321,
    };
    ui_layout_t lay;
    ui_draw_overlay(buf, w, h, stride, &ov, &lay);

    CHECK(lay.overlay_box.w > 100 && lay.overlay_box.h > 80);
    /* Bottom-right outside overlay must remain untouched. */
    CHECK(buf[(size_t)(h - 1) * (size_t)stride + (size_t)(w - 1)] == 0xFF102030u);
    /* Inside overlay must have changed. */
    CHECK(buf[(size_t)(lay.overlay_box.y + 4) * (size_t)stride + (size_t)(lay.overlay_box.x + 4)] != 0xFF102030u);

    CHECK(ui_hit_test_overlay(&lay,
                              (float)(lay.btn_overlay_stop.x + lay.btn_overlay_stop.w / 2),
                              (float)(lay.btn_overlay_stop.y + lay.btn_overlay_stop.h / 2)) == UI_ACT_OVERLAY_STOP);
    CHECK(ui_hit_test_overlay(&lay,
                              (float)(lay.btn_overlay_hide.x + lay.btn_overlay_hide.w / 2),
                              (float)(lay.btn_overlay_hide.y + lay.btn_overlay_hide.h / 2)) == UI_ACT_OVERLAY_HIDE);
    CHECK(ui_hit_test_overlay(&lay, 1000.0f, 2000.0f) == UI_ACT_NONE);

    free(buf);
}

static void test_font(void) {
    CHECK(font8x16_glyph('A') != font8x16_glyph('B'));
    CHECK(font8x16_glyph('\x01') == font8x16_glyph('?'));
    CHECK(font8x16_glyph('\xff') == font8x16_glyph('?'));
    const uint8_t *sp = font8x16_glyph(' ');
    for (int i = 0; i < FONT8X16_H; i++) CHECK(sp[i] == 0);
}

static void write_file(const char *path, const uint8_t *data, size_t len) {
    FILE *f = fopen(path, "wb");
    CHECK(f != NULL);
    CHECK(fwrite(data, 1, len, f) == len);
    fclose(f);
}

/* Run the icon command with the host shell against a fixture runtime dir. */
static bool icon_from(const char *dir, const char *bundle, uint8_t *out, size_t cap, size_t *len) {
    char cmd[2048];
    if (!isws_format_icon_cmd(dir, bundle, cmd, sizeof(cmd))) return false;
    FILE *p = popen(cmd, "r");
    CHECK(p != NULL);
    size_t text_cap = 512 * 1024, used = 0;
    char *text = malloc(text_cap);
    CHECK(text != NULL);
    size_t n;
    while ((n = fread(text + used, 1, text_cap - 1 - used, p)) > 0) used += n;
    text[used] = '\0';
    pclose(p);
    bool ok = isws_parse_icon_output(text, out, cap, len);
    free(text);
    return ok;
}

static void test_app_icons(void) {
    const char *good[] = {"Aidoku.app", "ChatGPT.app", "Claude.app", "OpenCode.app", "my_app-2.0.app", "A.app"};
    const char *bad[] = {NULL, "", ".app", "../etc", "a/b.app", ";id;.app", "../x.app", "a..b.app", ".hidden.app",
                         "-rf.app", "A pp.app", "App", "App.apps", "x'y.app", "$(id).app", "a\nb.app", "\xc3\xa9.app"};
    for (size_t i = 0; i < sizeof(good) / sizeof(*good); i++) CHECK(isws_app_bundle_name_valid(good[i]));
    for (size_t i = 0; i < sizeof(bad) / sizeof(*bad); i++) CHECK(!isws_app_bundle_name_valid(bad[i]));
    char longest[130];
    memset(longest, 'a', sizeof(longest));
    memcpy(longest + 124, ".app", 5); /* 128 bytes */
    CHECK(isws_app_bundle_name_valid(longest));
    memset(longest, 'a', sizeof(longest));
    memcpy(longest + 125, ".app", 5); /* 129 bytes */
    CHECK(!isws_app_bundle_name_valid(longest));

    char cmd[1024];
    CHECK(isws_format_icon_cmd(ISWS_IOSWINE_DIR, "Aidoku.app", cmd, sizeof(cmd)));
    CHECK(strstr(cmd, "cd '" ISWS_IOSWINE_DIR "'") == cmd);
    CHECK(!isws_format_icon_cmd(ISWS_IOSWINE_DIR, "../etc", cmd, sizeof(cmd)) && cmd[0] == '\0');
    CHECK(!isws_format_icon_cmd("relative", "Aidoku.app", cmd, sizeof(cmd)));
    CHECK(!isws_format_icon_cmd("/tmp/x'y", "Aidoku.app", cmd, sizeof(cmd)));
    CHECK(!isws_format_icon_cmd(ISWS_IOSWINE_DIR, "Aidoku.app", cmd, 16));

    uint8_t out[64];
    size_t len = 99;
    CHECK(isws_parse_icon_output("noise\nICON_BEGIN\niVBORw0KGgoAAQ==\n\nICON_END\n", out, sizeof(out), &len));
    CHECK(len == 10 && out[0] == 0x89 && out[8] == 0 && out[9] == 1);
    CHECK(!isws_parse_icon_output("ICON_BEGIN\niVBORw0KGgoAAQ==\n", out, sizeof(out), &len) && len == 0);
    CHECK(!isws_parse_icon_output("ICON_BEGIN\nAAAAAAAAAAAA\nICON_END", out, sizeof(out), &len)); /* not a PNG */
    CHECK(!isws_parse_icon_output("ICON_BEGIN\niVBORw0KGgo*AQ==\nICON_END", out, sizeof(out), &len));
    CHECK(!isws_parse_icon_output("ICON_BEGIN\niVBORw0KGgoAAQ==AA\nICON_END", out, sizeof(out), &len));
    CHECK(!isws_parse_icon_output("ICON_BEGIN\niVBORw0KGgoAAQ==\nICON_END", out, 9, &len));

    char root[192], path[256];
    snprintf(root, sizeof(root), "%s/isws-icons-XXXXXX", getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp");
    CHECK(mkdtemp(root) != NULL);
    static uint8_t png[300 * 1024];
    static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
    for (size_t i = 0; i < sizeof(png); i++) png[i] = (uint8_t)(i * 7 + 3);
    memcpy(png, sig, sizeof(sig));
    snprintf(path, sizeof(path), "%s/Good.app", root);
    CHECK(mkdir(path, 0755) == 0);
    snprintf(path, sizeof(path), "%s/Good.app/AppIcon60x60@2x.png", root);
    write_file(path, png, 1000);
    snprintf(path, sizeof(path), "%s/Good.app/AppIcon60x60@3x.png", root); /* never followed */
    CHECK(symlink("/etc/passwd", path) == 0);
    snprintf(path, sizeof(path), "%s/Other.app", root);
    CHECK(mkdir(path, 0755) == 0);
    snprintf(path, sizeof(path), "%s/Other.app/Big-Icon.png", root); /* over 256 KiB */
    write_file(path, png, sizeof(png));
    snprintf(path, sizeof(path), "%s/Other.app/Mid-Icon.png", root);
    write_file(path, png, 2000);
    snprintf(path, sizeof(path), "%s/Other.app/Tiny-Icon.png", root);
    write_file(path, png, 500);
    snprintf(path, sizeof(path), "%s/Max.app", root);
    CHECK(mkdir(path, 0755) == 0);
    snprintf(path, sizeof(path), "%s/Max.app/AppIcon76x76@2x~ipad.png", root);
    write_file(path, png, ISWS_APP_ICON_MAX);
    snprintf(path, sizeof(path), "%s/Linked.app", root);
    CHECK(symlink("Good.app", path) == 0);
    snprintf(path, sizeof(path), "%s/Empty.app", root);
    CHECK(mkdir(path, 0755) == 0);

    static uint8_t icon[ISWS_APP_ICON_MAX];
    CHECK(icon_from(root, "Good.app", icon, sizeof(icon), &len) && len == 1000 && !memcmp(icon, png, len));
    CHECK(icon_from(root, "Other.app", icon, sizeof(icon), &len) && len == 2000 && !memcmp(icon, png, len));
    snprintf(path, sizeof(path), "%s/Other.app/logo_2026_color60x60@2x.png", root);
    write_file(path, png, 700);
    CHECK(icon_from(root, "Other.app", icon, sizeof(icon), &len) && len == 700 && !memcmp(icon, png, len));
    CHECK(icon_from(root, "Max.app", icon, sizeof(icon), &len) && len == ISWS_APP_ICON_MAX && !memcmp(icon, png, len));
    CHECK(!icon_from(root, "Max.app", icon, sizeof(icon) - 1, &len));
    CHECK(!icon_from(root, "Linked.app", icon, sizeof(icon), &len));
    CHECK(!icon_from(root, "Empty.app", icon, sizeof(icon), &len));
    CHECK(!icon_from(root, "Missing.app", icon, sizeof(icon), &len));
    CHECK(!isws_sysinfo_read_app_icon("../etc", icon, sizeof(icon), &len) && len == 0);
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", root);
    CHECK(system(cmd) == 0);
}

int main(void) {
    CHECK(session_role("/system/bin/sh", ISWS_LAUNCH_SCRIPT) == LAUNCH_SCRIPT);
    CHECK(session_role("/system/bin/sh", "-c") == OTHER_PROCESS);
    CHECK(session_role("/system/bin/adbd", ISWS_LAUNCH_SCRIPT) == OTHER_PROCESS);
    CHECK(session_role("/system/bin/app_process64", ISWS_LAUNCH_SCRIPT) == OTHER_PROCESS);
    CHECK(session_role(ISWS_IOSWINE_DIR "/.iwt.abcdefgh/daemon-loader", "") == TRUST_PROCESS);
    CHECK(session_role(ISWS_IOSWINE_DIR "/.iwm.abcdefgh/audio-helper", "") == AV_HELPER);
    CHECK(session_role(ISWS_IOSWINE_DIR "/.iwm.abcdefgh/gles-helper", "") == AV_HELPER);
    CHECK(session_role(ISWS_IOSWINE_DIR "-other/.iwm.abcdefgh/helper", "") == OTHER_PROCESS);
    CHECK(session_role(ISWS_IOSWINE_DIR "/.iwg.abcdefgh/ro/ioswine-loader", "") == GUEST_LOADER);
    CHECK(session_role(ISWS_IOSWINE_DIR "/.iwg.abcdefgh/ro/WebKitHelper", "") == WEBKIT_PROCESS);
    CHECK(session_role(ISWS_IOSWINE_DIR "/.iwg.abcdefgh/root/WebKitHelper", "") == OTHER_PROCESS);
    CHECK(session_role(ISWS_IOSWINE_DIR "/.iwg.abc/defgh/ro/WebKitHelper", "") == OTHER_PROCESS);
    CHECK(session_dir_name(".iwm.abcdEF12") && session_dir_name(".iwt.ABCDEFGH") && session_dir_name(".iwg.01234567"));
    CHECK(!session_dir_name(".iwm.short") && !session_dir_name(".iwx.abcdefgh") && !session_dir_name(".iwt.abcdefgh1") &&
          !session_dir_name(".iwt.abc-efgh") && !session_dir_name(".iwt./bcdefgh"));
    isws_sysinfo_t info;
    isws_sysinfo_parse_probe(&info, "SCRIPT_PID=101\nTRUST_PID=202\nMETAL_PID=303\nPID=404\n");
    CHECK(info.launch_sh_running && info.launch_sh_pid == 101 && info.trustd_running && info.trustd_pid == 202);
    CHECK(info.metal_helper_running && info.loader_running && info.loader_pid == 404);
    test_font();
    test_formatters();
    test_app_commands();
    test_app_icons();
    test_sysinfo_parse();
    test_sysinfo_runtime();
    test_launch_settings();
    test_launcher_draw_and_hit(1080, 2400, 1088);
    test_launcher_draw_and_hit(1440, 3200, 1440);
    test_launcher_draw_and_hit(2400, 1080, 2400);
    test_launcher_draw_and_hit(400, 600, 400);
    test_launcher_draw_and_hit(640, 320, 640);
    test_overlay_draw_and_hit();
    printf("test_launcher_ui: %d checks, 0 failures\n", g_checks);
    return 0;
}
