/* ca_prof_test.c: host test for the IOSWINE_CA_PROFILE guest frame profiler
 * (libsystem_kernel/src/ca_prof.c).
 *
 * Build (plain and ASan/UBSan):
 *   cc -std=gnu11 -Wall -Wextra -Werror -DCA_PROF_HOST -Ilibsystem_kernel/src \
 *      tests/host/ca_prof_test.c libsystem_kernel/src/ca_prof.c -lpthread
 *
 * Covers: exact frame/skip/summary line formats, nearest-rank percentiles,
 * window bounds, exclusive nested stage accounting on a fake clock, decline /
 * same / reconfig outcomes, in-capture skips, rate-limited skip lines (idle
 * once per frame run, others first-then-1/s), cross-thread coalesce counters,
 * nested ticks, the 1 s summary, and the disabled (zero output) mode.
 * Pass -v to print the captured profiler output. */
#define _GNU_SOURCE
#include "ca_prof.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int g_fail, g_checks, g_verbose;
#define CHECK(c, ...) do { g_checks++; if (!(c)) { g_fail++; fprintf(stdout, "FAIL %s:%d: ", __FILE__, __LINE__); \
    fprintf(stdout, __VA_ARGS__); fputc('\n', stdout); } } while (0)

static char g_path[] = "/tmp/opencode/ca_prof_test.XXXXXX";
static int g_saved_stderr = -1;
static char *g_out;
static size_t g_out_len;

static void capture_begin(void) {
    fflush(stderr);
    int fd = mkstemp(g_path);
    if (fd < 0) {
        strcpy(g_path, "ca_prof_test.XXXXXX");
        fd = mkstemp(g_path);
    }
    if (fd < 0) { perror("mkstemp"); exit(2); }
    g_saved_stderr = dup(2);
    dup2(fd, 2);
    close(fd);
}

static void capture_end(void) {
    fflush(stderr);
    dup2(g_saved_stderr, 2);
    close(g_saved_stderr);
    FILE *f = fopen(g_path, "rb");
    if (!f) { perror("fopen"); exit(2); }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    free(g_out);
    g_out = malloc((size_t)n + 1);
    g_out_len = fread(g_out, 1, (size_t)n, f);
    g_out[g_out_len] = '\0';
    fclose(f);
    unlink(g_path);
    strcpy(g_path + strlen(g_path) - 6, "XXXXXX");
    if (g_verbose) fputs(g_out, stdout);
}

static int count_sub(const char *hay, const char *needle) {
    int c = 0;
    size_t nl = strlen(needle);
    for (const char *p = hay; (p = strstr(p, needle)); p += nl) c++;
    return c;
}

/* Return the n-th (0-based) output line starting with prefix, copied into buf. */
static const char *line_with(const char *prefix, int nth, char *buf, size_t cap) {
    const char *p = g_out;
    while (p && *p) {
        const char *e = strchr(p, '\n');
        size_t len = e ? (size_t)(e - p) : strlen(p);
        if (!strncmp(p, prefix, strlen(prefix)) && nth-- == 0) {
            if (len >= cap) len = cap - 1;
            memcpy(buf, p, len);
            buf[len] = 0;
            return buf;
        }
        p = e ? e + 1 : NULL;
    }
    buf[0] = 0;
    return NULL;
}

static uint64_t g_now;
static uint64_t fake_now(void) { return g_now; }
static void adv_us(uint64_t us) { g_now += us * 1000; }

static void test_format(void) {
    ca_prof_frame f = {0};
    f.t_ms = 123456;
    f.seq = 42;
    f.gap_us = 16733;
    for (int i = 0; i < CA_PROF_ST_N; ++i) f.stage_us[i] = 100u * (uint64_t)(i + 1);
    f.upload_bytes = 65536;
    f.total_us = 4500;
    f.nodes = 310;
    f.draws = 77;
    f.fallback = 2;
    f.declined = "presentation-animation";
    f.anim = 5;
    f.src = CA_PROF_SRC_DISPLAYLINK;
    f.out = CA_PROF_OUT_DECLINED;
    f.scene = 0;
    f.uploads = 3;
    f.coalesced = 1;
    f.rpc_us = 812;
    char b[640];
    size_t n = ca_prof_format_frame(b, sizeof(b), &f);
    b[n] = 0;
    const char *want =
        "[ca-prof] t_ms=123456 frame=42 gap_ms=16.7 pre_us=100 walk_us=200 encode_us=300 raster_us=400 "
        "pix_us=500 upload_us=600 upload_bytes=65536 submit_us=700 wait_us=800 post_us=900 total_us=4500 "
        "nodes=310 draws=77 fallback=2 declined=presentation-animation anim=5 src=displaylink out=declined "
        "scene=0 uploads=3 coalesced=1 rpc_us=812\n";
    CHECK(!strcmp(b, want), "frame format:\n%s", b);

    f.declined = "bad reason\n";
    f.out = CA_PROF_OUT_NEW;
    f.src = CA_PROF_SRC_COMMIT;
    n = ca_prof_format_frame(b, sizeof(b), &f);
    b[n] = 0;
    CHECK(strstr(b, " declined=bad_reason_ ") && strstr(b, " src=commit out=new "), "sanitise: %s", b);
    f.reuse = 2;
    f.stale = 3;
    f.model = "group-opacity";
    n = ca_prof_format_frame(b, sizeof(b), &f);
    b[n] = 0;
    CHECK(strstr(b, " rpc_us=812 reuse=2 stale=3 model=group-opacity\n") != NULL, "model/reuse: %s", b);
    f.reuse = 0;
    f.stale = 0;
    f.model = NULL;

    /* Truncation keeps a terminating newline and never overruns. */
    char small[40];
    memset(small, 'x', sizeof(small));
    n = ca_prof_format_frame(small, 32, &f);
    CHECK(n == 32 && small[31] == '\n' && small[32] == 'x', "truncate n=%zu", n);

    n = ca_prof_format_skip(b, sizeof(b), 99, CA_PROF_SKIP_BACKOFF, 4, 1234);
    b[n] = 0;
    CHECK(!strcmp(b, "[ca-prof] skip t_ms=99 reason=retry-backoff n=4 pre_us=1234\n"), "skip: %s", b);
    n = ca_prof_format_skip(b, sizeof(b), 5, CA_PROF_SKIP_IDLE, 1, 0);
    b[n] = 0;
    CHECK(!strcmp(b, "[ca-prof] skip t_ms=5 reason=idle n=1\n"), "skip idle: %s", b);
    CHECK(!strcmp(ca_prof_skip_name(99), "?"), "skip name oob");
}

static void test_percentile(void) {
    uint32_t v[] = {5, 1, 3, 2, 4};
    CHECK(ca_prof_percentile(v, 5, 50) == 3, "p50");
    CHECK(ca_prof_percentile(v, 5, 95) == 5, "p95");
    CHECK(ca_prof_percentile(v, 5, 0) == 1, "p0");
    CHECK(ca_prof_percentile(v, 5, 100) == 5, "p100");
    CHECK(ca_prof_percentile(v, 0, 50) == 0, "empty");
    uint32_t w[20];
    for (int i = 0; i < 20; ++i) w[i] = (uint32_t)(20 - i) * 1000; /* 1000..20000 */
    CHECK(ca_prof_percentile(w, 20, 95) == 19000, "p95 of 20 = %u", w[18]);
    CHECK(ca_prof_percentile(w, 20, 50) == 10000, "p50 of 20");
}

static void test_window(void) {
    static ca_prof_window w;
    ca_prof_window_reset(&w, 1000000);
    ca_prof_frame f = {0};
    /* 9 new frames 16.7 ms apart, one 50 ms hitch, one decline with fallback. */
    for (int i = 0; i < 10; ++i) {
        f.out = CA_PROF_OUT_NEW;
        f.total_us = 3000 + (uint64_t)i * 100;
        f.stage_us[CA_PROF_ST_WAIT] = 10;
        f.upload_bytes = 100;
        f.stage_us[CA_PROF_ST_RASTER] = 1000;
        ca_prof_window_add(&w, &f, i == 0 ? 0 : i == 5 ? 50000 : 16700);
    }
    f.out = CA_PROF_OUT_DECLINED;
    f.fallback = 1;
    f.total_us = 9000;
    f.stale = 2;
    ca_prof_window_add(&w, &f, 0);
    w.skips[CA_PROF_SKIP_IDLE] = 7;
    w.skips[CA_PROF_SKIP_PUMP_BUSY] = 2;
    char b[400];
    size_t n = ca_prof_format_summary(b, sizeof(b), &w, 2000000, 777);
    b[n] = 0;
    const char *want =
        "[ca-prof-sum] t_ms=777 win_ms=1000 fps=10.0 p50_ms=16.7 p95_ms=50.0 max_ms=50.0 frames=10 "
        "captures=11 declines=1 cpu_fallback_frames=1 tick_p95_us=9000 tick_max_us=9000 wait_us=110 "
        "upload_bytes=1100 main_us=43500 main_pct=4.4 raster_us=11000 stale=2 skips=idle:7,pump-busy:2\n";
    CHECK(!strcmp(b, want), "summary:\n%s", b);

    /* Sample arrays are bounded; max still tracks overflowed samples. */
    ca_prof_window_reset(&w, 0);
    f = (ca_prof_frame){.out = CA_PROF_OUT_NEW, .total_us = 1};
    for (unsigned i = 0; i < CA_PROF_WIN_MAX + 50; ++i) ca_prof_window_add(&w, &f, i == CA_PROF_WIN_MAX + 10 ? 99000 : 8000);
    CHECK(w.n_iv == CA_PROF_WIN_MAX && w.n_tick == CA_PROF_WIN_MAX && w.max_iv_us == 99000, "bounds n=%u", w.n_iv);
    n = ca_prof_format_summary(b, sizeof(b), &w, 0, 0);
    b[n] = 0;
    CHECK(strstr(b, " win_ms=0 fps=0.0 ") && strstr(b, " skips=-\n"), "empty span: %s", b);
}

static void *coalesce_thread(void *arg) {
    (void)arg;
    for (int i = 0; i < 1000; ++i) CA_PROF_COALESCE(CA_PROF_SKIP_PUMP_BUSY);
    return NULL;
}

/* One full displaylink frame with nested stages; returns nothing, checks the line. */
static void frame_new(uint32_t scene_id) {
    CA_PROF_TICK_BEGIN(CA_PROF_SRC_DISPLAYLINK);
    adv_us(1000);                               /* pre: commit/layout */
    CA_PROF_CAPTURE_BEGIN();
    adv_us(100);                                /* encode: capture prologue */
    int walk = CA_PROF_ENTER(CA_PROF_ST_WALK);
    adv_us(2000);
    int enc = CA_PROF_ENTER(CA_PROF_ST_ENCODE); /* read_paint */
    adv_us(500);
    int ras = CA_PROF_ENTER(CA_PROF_ST_RASTER);
    adv_us(3000);
    int up = CA_PROF_ENTER(CA_PROF_ST_UPLOAD);  /* raster_subtree uploads its texture */
    adv_us(400);
    CA_PROF_UPLOAD(4096);
    CA_PROF_LEAVE(up);
    CA_PROF_LEAVE(ras);
    int pix = CA_PROF_ENTER(CA_PROF_ST_PIX);
    adv_us(250);
    CA_PROF_LEAVE(pix);
    CA_PROF_LEAVE(enc);
    CA_PROF_ANIM();
    CA_PROF_ANIM();
    adv_us(1000);
    CA_PROF_LEAVE(walk);
    CA_PROF_SCENE(120, 40, 1);
    CA_PROF_SCENE_ID(scene_id);
    int sub = CA_PROF_ENTER(CA_PROF_ST_SUBMIT);
    int wait = CA_PROF_ENTER(CA_PROF_ST_WAIT); /* both ring slots busy */
    adv_us(6000);
    CA_PROF_LEAVE(wait);
    adv_us(50);
    CA_PROF_LEAVE(sub);
    CA_PROF_CAPTURE_END(1);
    adv_us(300);                                /* post: animation probe */
    CA_PROF_TICK_END();
}

static void test_runtime(void) {
    char l[700];
    ca_prof_test_reset();
    ca_prof_test_set_clock(fake_now);
    setenv("IOSWINE_CA_PROFILE", "1", 1);
    g_now = 5000000000ull;

    capture_begin();
    CHECK(CA_PROF_ENTER(CA_PROF_ST_WALK) == -1, "enter outside a tick");
    CHECK(ca_prof_init() == 1, "enabled");
    uint64_t t0 = g_now;
    frame_new(7);
    capture_end();
    CHECK(count_sub(g_out, "[ca-prof] enabled clock=boottime\n") == 1, "hello: %s", g_out);
    line_with("[ca-prof] t_ms=", 0, l, sizeof(l));
    CHECK(strstr(l, " frame=1 gap_ms=0.0 pre_us=1000 walk_us=3000 encode_us=600 raster_us=3000 pix_us=250 "
                    "upload_us=400 upload_bytes=4096 submit_us=50 wait_us=6000 post_us=300 total_us=14600 "
                    "nodes=120 draws=40 fallback=1 declined=- anim=2 src=displaylink out=new scene=7 uploads=1 "
                    "coalesced=0 rpc_us=0") != NULL, "frame 1: %s", l);

    /* Second frame 16.7 ms after the first start: declined, kept sources. */
    g_now = t0 + 16700000;
    capture_begin();
    CA_PROF_TICK_BEGIN(CA_PROF_SRC_PUMP);
    CA_PROF_CAPTURE_BEGIN();
    adv_us(700);
    CA_PROF_DECLINE("layer-transform");
    CA_PROF_CAPTURE_END(0);
    CA_PROF_TICK_END();
    /* Third: an async submit RPC completed on the worker meanwhile; same scene. */
    uint64_t rpc0 = CA_PROF_NOW();
    adv_us(2500);
    CA_PROF_RPC(rpc0);
    g_now = t0 + 33400000;
    CA_PROF_TICK_BEGIN(CA_PROF_SRC_COMMIT);
    CA_PROF_CAPTURE_BEGIN();
    CA_PROF_OUT(CA_PROF_OUT_SAME);
    CA_PROF_CAPTURE_END(0);
    CA_PROF_TICK_END();
    capture_end();
    line_with("[ca-prof] t_ms=", 0, l, sizeof(l));
    CHECK(strstr(l, " frame=2 gap_ms=16.7 ") && strstr(l, " total_us=700 ") &&
          strstr(l, " declined=layer-transform ") && strstr(l, " src=pump out=declined scene=0 "), "frame 2: %s", l);
    line_with("[ca-prof] t_ms=", 1, l, sizeof(l));
    CHECK(strstr(l, " frame=3 gap_ms=16.7 ") && strstr(l, " src=commit out=same ") && strstr(l, " rpc_us=2500"),
          "frame 3: %s", l);

    /* In-capture skips: first printed with the pre time, repeats within 1 s are counted only. */
    capture_begin();
    for (int i = 0; i < 3; ++i) {
        CA_PROF_TICK_BEGIN(CA_PROF_SRC_PUMP);
        adv_us(200);
        CA_PROF_CAPTURE_BEGIN();
        int r = CA_PROF_SKIP(CA_PROF_SKIP_BACKOFF);
        CHECK(r == 0, "skip value");
        CA_PROF_CAPTURE_END(r);
        CA_PROF_TICK_END();
        adv_us(16000);
    }
    /* Idle ticks: one line per idle run after a captured frame. */
    for (int i = 0; i < 5; ++i) {
        (void)CA_PROF_SKIP(CA_PROF_SKIP_IDLE);
        adv_us(16000);
    }
    /* A tick that never reached capture (no windows). */
    CA_PROF_TICK_BEGIN(CA_PROF_SRC_PUMP);
    adv_us(50);
    CA_PROF_TICK_END();
    capture_end();
    CHECK(count_sub(g_out, "[ca-prof] skip ") == 3, "skip lines: %s", g_out);
    CHECK(count_sub(g_out, "reason=retry-backoff n=1 pre_us=200\n") == 1, "backoff: %s", g_out);
    CHECK(count_sub(g_out, "reason=idle n=1\n") == 1, "idle once: %s", g_out);
    CHECK(count_sub(g_out, "reason=no-windows n=1 pre_us=50\n") == 1, "no-windows: %s", g_out);
    CHECK(count_sub(g_out, "[ca-prof] t_ms=") == 0, "skips print no frame line: %s", g_out);

    /* Cross-thread coalesce counters are drained by the next tick. */
    pthread_t th[2];
    for (int i = 0; i < 2; ++i) pthread_create(&th[i], NULL, coalesce_thread, NULL);
    for (int i = 0; i < 2; ++i) pthread_join(th[i], NULL);
    CA_PROF_COALESCE(CA_PROF_SKIP_FOLDED);
    adv_us(1200000); /* also crosses the summary window and the backoff rate limit */
    capture_begin();
    frame_new(8);
    capture_end();
    CHECK(count_sub(g_out, "reason=pump-busy n=2000\n") == 1, "pump-busy: %s", g_out);
    CHECK(count_sub(g_out, "reason=folded n=1\n") == 1, "folded: %s", g_out);
    line_with("[ca-prof] t_ms=", 0, l, sizeof(l));
    CHECK(strstr(l, " frame=4 ") && strstr(l, " coalesced=2001 ") && strstr(l, " scene=8 "), "frame 4: %s", l);
    /* The window closed at frame 4's tick start: frames 1-3, skips and the pump-busy drain. */
    line_with("[ca-prof-sum]", 0, l, sizeof(l));
    CHECK(strstr(l, " fps=0.7 p50_ms=0.0 p95_ms=0.0 max_ms=0.0 frames=1 captures=3 declines=1 cpu_fallback_frames=1 ") &&
          strstr(l, " skips=idle:5,no-windows:1,retry-backoff:3,pump-busy:2000"),
          "summary 1: %s", l);

    /* Next scene 16.7 ms later; the idle run before frame 4 is not an interval. */
    g_now += 16700000 - 14600000;
    capture_begin();
    frame_new(9);
    adv_us(1100000);
    (void)CA_PROF_SKIP(CA_PROF_SKIP_IDLE);
    capture_end();
    line_with("[ca-prof-sum]", 0, l, sizeof(l));
    CHECK(strstr(l, " p50_ms=16.7 p95_ms=16.7 max_ms=16.7 frames=2 captures=2 declines=0 cpu_fallback_frames=2 ") &&
          strstr(l, " skips=idle:1,folded:1"),
          "summary 2: %s", l);

    /* Nested tick (snapshot_render_now inside a tick) is folded into the outer one. */
    capture_begin();
    CA_PROF_TICK_BEGIN(CA_PROF_SRC_PUMP);
    CA_PROF_CAPTURE_BEGIN();
    CA_PROF_TICK_BEGIN(CA_PROF_SRC_COMMIT);
    CA_PROF_CAPTURE_BEGIN();
    CA_PROF_DECLINE("inner");
    CA_PROF_TICK_END();
    adv_us(10);
    CA_PROF_CAPTURE_END(1);
    CA_PROF_TICK_END();
    capture_end();
    CHECK(count_sub(g_out, "[ca-prof] t_ms=") == 1 && strstr(g_out, " declined=- ") && strstr(g_out, " src=pump out=new "),
          "nested: %s", g_out);
    ca_prof_test_set_clock(NULL);
}

static void test_disabled(void) {
    ca_prof_test_reset();
    ca_prof_test_set_clock(fake_now);
    unsetenv("IOSWINE_CA_PROFILE");
    capture_begin();
    frame_new(1);
    (void)CA_PROF_SKIP(CA_PROF_SKIP_IDLE);
    CHECK(ca_prof_state == 1, "state off %d", ca_prof_state);
    CHECK(CA_PROF_ENTER(CA_PROF_ST_WALK) == -1 && CA_PROF_NOW() == 0, "hooks inert");
    frame_new(2);
    capture_end();
    CHECK(g_out_len == 0, "disabled output: %s", g_out);
    ca_prof_test_reset();
    setenv("IOSWINE_CA_PROFILE", "10", 1);
    capture_begin();
    frame_new(3);
    capture_end();
    CHECK(g_out_len == 0 && ca_prof_state == 1, "only exactly 1 enables: %s", g_out);
    ca_prof_test_set_clock(NULL);
}

int main(int argc, char **argv) {
    g_verbose = argc > 1 && !strcmp(argv[1], "-v");
    test_format();
    test_percentile();
    test_window();
    test_runtime();
    test_disabled();
    if (g_fail) {
        printf("ca_prof_test: %d/%d checks FAILED\n", g_fail, g_checks);
        return 1;
    }
    printf("ca_prof_test: %d checks OK\n", g_checks);
    return 0;
}
