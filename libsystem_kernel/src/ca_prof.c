/* SPDX-License-Identifier: MIT
 * Guest CA frame profiler, see ca_prof.h. Freestanding, no allocation.
 * Built two ways: default libsystem_kernel (linux.h, lsk_getenv, CNTVCT) and
 * CA_PROF_HOST for host unit tests (libc, injectable clock). */
#include "ca_prof.h"

#ifdef CA_PROF_HOST
#include <stdlib.h>
#include <time.h>
#include <unistd.h>
static long prof_write(const char *buf, size_t n) { return (long)write(2, buf, n); }
static const char *prof_env(void) { return getenv("IOSWINE_CA_PROFILE"); }
static uint64_t host_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
static uint64_t (*g_now_ns)(void) = host_now_ns;
static uint64_t prof_ticks(void) { return g_now_ns(); }
static uint64_t prof_freq(void) { return 1000000000ull; }
static uint64_t prof_wall_ms(void) { return g_now_ns() / 1000000ull; }
#else
#include "linux.h"
extern const char *lsk_getenv(const char *);
static long prof_write(const char *buf, size_t n) { return sys_write(2, buf, n); }
static const char *prof_env(void) { return lsk_getenv("IOSWINE_CA_PROFILE"); }
static uint64_t prof_ticks(void) {
    uint64_t v;
    __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(v));
    return v;
}
static uint64_t prof_freq(void) {
    uint64_t f;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f));
    return f ? f : 1;
}
/* CLOCK_BOOTTIME, the clock behind /proc/uptime used by zeus-run timeline.txt. */
static uint64_t prof_wall_ms(void) {
    long ts[2];
    if (sys3(SYS_clock_gettime, 7 /* CLOCK_BOOTTIME */, ts, 0) != 0)
        return 0;
    return (uint64_t)ts[0] * 1000ull + (uint64_t)ts[1] / 1000000ull;
}
#endif

/* ---------------------------------------------------------------- */
/* Formatting                                                        */
/* ---------------------------------------------------------------- */

static size_t put_str(char *b, size_t n, size_t cap, const char *s) {
    while (s && *s && n + 1 < cap) b[n++] = *s++;
    return n;
}

/* A value token: spaces and control bytes become '_'. */
static size_t put_val(char *b, size_t n, size_t cap, const char *s) {
    while (s && *s && n + 1 < cap) {
        char c = *s++;
        b[n++] = (c <= ' ' || c > '~') ? '_' : c;
    }
    return n;
}

static size_t put_u64(char *b, size_t n, size_t cap, uint64_t v) {
    char d[20];
    unsigned k = 0;
    do {
        d[k++] = (char)('0' + v % 10);
        v /= 10;
    } while (v);
    while (k && n + 1 < cap) b[n++] = d[--k];
    return n;
}

/* Microseconds as milliseconds with one decimal. */
static size_t put_ms1(char *b, size_t n, size_t cap, uint64_t us) {
    n = put_u64(b, n, cap, us / 1000);
    if (n + 1 < cap) b[n++] = '.';
    return put_u64(b, n, cap, (us / 100) % 10);
}

static size_t put_field(char *b, size_t n, size_t cap, const char *name, uint64_t v) {
    n = put_str(b, n, cap, name);
    return put_u64(b, n, cap, v);
}

static size_t put_end(char *b, size_t n, size_t cap) {
    if (!cap) return 0;
    if (n >= cap) n = cap - 1;
    b[n++] = '\n';
    return n;
}

static const char *const g_stage_field[CA_PROF_ST_N] = {
    " pre_us=", " walk_us=", " encode_us=", " raster_us=", " pix_us=", " upload_us=", " submit_us=",
    " wait_us=", " post_us=",
};
static const char *const g_src_name[] = {"pump", "displaylink", "commit"};
static const char *const g_out_name[] = {"none", "new", "same", "declined", "reconfig"};
static const char *const g_skip_name[CA_PROF_SKIP_N] = {
    "idle", "no-windows", "retry-backoff", "reentrant", "stopped", "scanout-pending", "pump-busy", "folded", "presenter-busy",
};

const char *ca_prof_skip_name(int reason) {
    return reason >= 0 && reason < CA_PROF_SKIP_N ? g_skip_name[reason] : "?";
}

size_t ca_prof_format_frame(char *b, size_t cap, const ca_prof_frame *f) {
    /* Keep the stage fields before total_us; one extra stage field fits after upload_us. */
    size_t n = put_field(b, 0, cap, "[ca-prof] t_ms=", f->t_ms);
    n = put_field(b, n, cap, " frame=", f->seq);
    n = put_str(b, n, cap, " gap_ms=");
    n = put_ms1(b, n, cap, f->gap_us);
    for (int i = 0; i < CA_PROF_ST_N; ++i) {
        n = put_field(b, n, cap, g_stage_field[i], f->stage_us[i]);
        if (i == CA_PROF_ST_UPLOAD) n = put_field(b, n, cap, " upload_bytes=", f->upload_bytes);
    }
    n = put_field(b, n, cap, " total_us=", f->total_us);
    n = put_field(b, n, cap, " nodes=", f->nodes);
    n = put_field(b, n, cap, " draws=", f->draws);
    n = put_field(b, n, cap, " fallback=", f->fallback);
    n = put_str(b, n, cap, " declined=");
    n = put_val(b, n, cap, f->declined && *f->declined ? f->declined : "-");
    n = put_field(b, n, cap, " anim=", f->anim);
    n = put_str(b, n, cap, " src=");
    n = put_str(b, n, cap, f->src >= 0 && f->src <= CA_PROF_SRC_COMMIT ? g_src_name[f->src] : "?");
    n = put_str(b, n, cap, " out=");
    n = put_str(b, n, cap, f->out >= 0 && f->out <= CA_PROF_OUT_RECONFIG ? g_out_name[f->out] : "?");
    n = put_field(b, n, cap, " scene=", f->scene);
    n = put_field(b, n, cap, " uploads=", f->uploads);
    n = put_field(b, n, cap, " coalesced=", f->coalesced);
    n = put_field(b, n, cap, " rpc_us=", f->rpc_us);
    if (f->reuse) n = put_field(b, n, cap, " reuse=", f->reuse);
    if (f->stale) n = put_field(b, n, cap, " stale=", f->stale);
    if (f->model && *f->model) {
        n = put_str(b, n, cap, " model=");
        n = put_val(b, n, cap, f->model);
    }
    if (f->submodel && *f->submodel) {
        n = put_str(b, n, cap, " submodel=");
        n = put_val(b, n, cap, f->submodel);
    }
    return put_end(b, n, cap);
}

size_t ca_prof_format_skip(char *b, size_t cap, uint64_t t_ms, int reason, uint32_t count, uint64_t pre_us) {
    size_t n = put_field(b, 0, cap, "[ca-prof] skip t_ms=", t_ms);
    n = put_str(b, n, cap, " reason=");
    n = put_str(b, n, cap, ca_prof_skip_name(reason));
    n = put_field(b, n, cap, " n=", count);
    if (pre_us) n = put_field(b, n, cap, " pre_us=", pre_us);
    return put_end(b, n, cap);
}

void ca_prof_window_reset(ca_prof_window *w, uint64_t now_us) {
    uint8_t *p = (uint8_t *)w;
    for (size_t i = 0; i < sizeof(*w); ++i) p[i] = 0;
    w->start_us = now_us;
}

static uint32_t clamp_u32(uint64_t v) { return v > 0xffffffffull ? 0xffffffffu : (uint32_t)v; }

void ca_prof_window_add(ca_prof_window *w, const ca_prof_frame *f, uint64_t interval_us) {
    w->lines++;
    if (f->out == CA_PROF_OUT_NEW) {
        w->new_frames++;
        if (interval_us) {
            if (w->n_iv < CA_PROF_WIN_MAX) w->iv_us[w->n_iv++] = clamp_u32(interval_us);
            if (interval_us > w->max_iv_us) w->max_iv_us = interval_us;
        }
    }
    if (f->out == CA_PROF_OUT_DECLINED) w->declines++;
    if (f->fallback) w->fallback_frames++;
    if (w->n_tick < CA_PROF_WIN_MAX) w->tick_us[w->n_tick++] = clamp_u32(f->total_us);
    if (f->total_us > w->max_tick_us) w->max_tick_us = f->total_us;
    w->wait_us += f->stage_us[CA_PROF_ST_WAIT];
    w->upload_bytes += f->upload_bytes;
    w->main_us += f->total_us;
    w->raster_us += f->stage_us[CA_PROF_ST_RASTER];
    w->stale += f->stale;
}

uint32_t ca_prof_percentile(uint32_t *v, uint32_t n, unsigned pct) {
    if (!n) return 0;
    for (uint32_t i = 1; i < n; ++i) {
        uint32_t x = v[i], j = i;
        while (j && v[j - 1] > x) {
            v[j] = v[j - 1];
            --j;
        }
        v[j] = x;
    }
    if (pct > 100) pct = 100;
    uint64_t rank = ((uint64_t)pct * n + 99) / 100;
    return v[rank ? rank - 1 : 0];
}

size_t ca_prof_format_summary(char *b, size_t cap, ca_prof_window *w, uint64_t now_us, uint64_t t_ms) {
    uint64_t span = now_us > w->start_us ? now_us - w->start_us : 0;
    /* fps x10 = new scenes per second, one decimal. */
    uint64_t fps10 = span ? ((uint64_t)w->new_frames * 10000000ull + span / 2) / span : 0;
    uint32_t p50 = ca_prof_percentile(w->iv_us, w->n_iv, 50);
    uint32_t p95 = ca_prof_percentile(w->iv_us, w->n_iv, 95);
    uint32_t tick95 = ca_prof_percentile(w->tick_us, w->n_tick, 95);
    size_t n = put_field(b, 0, cap, "[ca-prof-sum] t_ms=", t_ms);
    n = put_str(b, n, cap, " win_ms=");
    n = put_u64(b, n, cap, span / 1000);
    n = put_str(b, n, cap, " fps=");
    n = put_u64(b, n, cap, fps10 / 10);
    if (n + 1 < cap) b[n++] = '.';
    n = put_u64(b, n, cap, fps10 % 10);
    n = put_str(b, n, cap, " p50_ms=");
    n = put_ms1(b, n, cap, p50);
    n = put_str(b, n, cap, " p95_ms=");
    n = put_ms1(b, n, cap, p95);
    n = put_str(b, n, cap, " max_ms=");
    n = put_ms1(b, n, cap, w->max_iv_us);
    n = put_field(b, n, cap, " frames=", w->new_frames);
    n = put_field(b, n, cap, " captures=", w->lines);
    n = put_field(b, n, cap, " declines=", w->declines);
    n = put_field(b, n, cap, " cpu_fallback_frames=", w->fallback_frames);
    n = put_field(b, n, cap, " tick_p95_us=", tick95);
    n = put_field(b, n, cap, " tick_max_us=", w->max_tick_us);
    n = put_field(b, n, cap, " wait_us=", w->wait_us);
    n = put_field(b, n, cap, " upload_bytes=", w->upload_bytes);
    /* Share of wall time the app's main thread spent in capture ticks. */
    uint64_t main_pct10 = span ? (w->main_us * 1000ull + span / 2) / span : 0;
    n = put_field(b, n, cap, " main_us=", w->main_us);
    n = put_str(b, n, cap, " main_pct=");
    n = put_u64(b, n, cap, main_pct10 / 10);
    if (n + 1 < cap) b[n++] = '.';
    n = put_u64(b, n, cap, main_pct10 % 10);
    n = put_field(b, n, cap, " raster_us=", w->raster_us);
    if (w->stale) n = put_field(b, n, cap, " stale=", w->stale);
    n = put_str(b, n, cap, " skips=");
    int any = 0;
    for (int i = 0; i < CA_PROF_SKIP_N; ++i) {
        if (!w->skips[i]) continue;
        if (any && n + 1 < cap) b[n++] = ',';
        n = put_str(b, n, cap, g_skip_name[i]);
        if (n + 1 < cap) b[n++] = ':';
        n = put_u64(b, n, cap, w->skips[i]);
        any = 1;
    }
    if (!any) n = put_str(b, n, cap, "-");
    return put_end(b, n, cap);
}

/* ---------------------------------------------------------------- */
/* Runtime (main thread unless noted)                                */
/* ---------------------------------------------------------------- */

int ca_prof_state;

static struct {
    uint64_t freq;
    int depth, capture, out, stage, skip;
    uint64_t mark, start;
    uint64_t acc[CA_PROF_ST_N];
    ca_prof_frame f;
    uint64_t seq, prev_start, last_new;
    int have_prev, have_new, frame_since_idle, idle_since_new;
    uint32_t pend[CA_PROF_SKIP_N];
    uint64_t last_print[CA_PROF_SKIP_N];
    int printed[CA_PROF_SKIP_N];
    ca_prof_window win;
} P;

/* Written by other threads. */
static uint32_t g_coalesced[2];
static uint64_t g_rpc_us;

static uint64_t ticks_to_us(uint64_t t) {
    uint64_t f = P.freq ? P.freq : 1;
    return t / f * 1000000ull + t % f * 1000000ull / f;
}

static void emit(const char *b, size_t n) {
    if (n) (void)prof_write(b, n);
}

int ca_prof_init(void) {
    if (ca_prof_state) return ca_prof_state == 2;
    const char *v = prof_env();
    P.freq = prof_freq();
    uint64_t now = prof_ticks();
    ca_prof_window_reset(&P.win, ticks_to_us(now));
    __atomic_store_n(&ca_prof_state, v && v[0] == '1' && !v[1] ? 2 : 1, __ATOMIC_RELEASE);
    if (ca_prof_state == 2) {
        static const char hello[] = "[ca-prof] enabled clock=boottime\n";
        emit(hello, sizeof(hello) - 1);
    }
    return ca_prof_state == 2;
}

uint64_t ca_prof_ticks(void) { return prof_ticks(); }

static void maybe_summary(uint64_t now_us) {
    if (now_us - P.win.start_us < 1000000ull) return;
    if (P.win.lines) {
        char line[400];
        emit(line, ca_prof_format_summary(line, sizeof(line), &P.win, now_us, prof_wall_ms()));
    }
    ca_prof_window_reset(&P.win, now_us);
}

/* Count a skip; print "first, then at most once a second" per reason. Idle
 * runs print only once after each captured frame. */
static void note_skip(int r, uint32_t count, uint64_t now_us, uint64_t pre_us) {
    if (r < 0 || r >= CA_PROF_SKIP_N || !count) return;
    P.win.skips[r] += count;
    P.pend[r] += count;
    if (r == CA_PROF_SKIP_IDLE) P.idle_since_new = 1;
    int due = r == CA_PROF_SKIP_IDLE ? P.frame_since_idle
                                     : !P.printed[r] || now_us - P.last_print[r] >= 1000000ull;
    if (due) {
        char line[160];
        emit(line, ca_prof_format_skip(line, sizeof(line), prof_wall_ms(), r, P.pend[r], pre_us));
        P.pend[r] = 0;
        P.last_print[r] = now_us;
        P.printed[r] = 1;
        if (r == CA_PROF_SKIP_IDLE) P.frame_since_idle = 0;
    }
    maybe_summary(now_us);
}

static void drain_coalesced(uint64_t now_us) {
    uint32_t busy = __atomic_exchange_n(&g_coalesced[0], 0u, __ATOMIC_ACQ_REL);
    uint32_t folded = __atomic_exchange_n(&g_coalesced[1], 0u, __ATOMIC_ACQ_REL);
    P.f.coalesced = busy + folded;
    note_skip(CA_PROF_SKIP_PUMP_BUSY, busy, now_us, 0);
    note_skip(CA_PROF_SKIP_FOLDED, folded, now_us, 0);
}

static void switch_stage(int stage, uint64_t now) {
    P.acc[P.stage] += now - P.mark;
    P.stage = stage;
    P.mark = now;
}

void ca_prof_tick_begin(int src) {
    if (!ca_prof_init()) return;
    if (P.depth++) return; /* nested tick: accounted to the outer one */
    uint64_t now = prof_ticks();
    for (int i = 0; i < CA_PROF_ST_N; ++i) P.acc[i] = 0;
    uint8_t *p = (uint8_t *)&P.f;
    for (size_t i = 0; i < sizeof(P.f); ++i) p[i] = 0;
    P.f.src = src;
    P.capture = 0;
    P.out = CA_PROF_OUT_NONE;
    P.skip = -1;
    P.stage = CA_PROF_ST_PRE;
    P.start = P.mark = now;
    drain_coalesced(ticks_to_us(now));
}

void ca_prof_capture_begin(void) {
    if (P.depth != 1) return;
    P.capture = 1;
    switch_stage(CA_PROF_ST_ENCODE, prof_ticks());
}

void ca_prof_capture_end(int ret) {
    if (P.depth != 1 || !P.capture) return;
    if (ret > 0) P.out = CA_PROF_OUT_NEW;
    switch_stage(CA_PROF_ST_POST, prof_ticks());
}

int ca_prof_enter(int stage) {
    if (P.depth != 1 || stage < 0 || stage >= CA_PROF_ST_N) return -1;
    int prev = P.stage;
    switch_stage(stage, prof_ticks());
    return prev;
}

void ca_prof_leave(int token) {
    if (P.depth != 1 || token < 0 || token >= CA_PROF_ST_N) return;
    switch_stage(token, prof_ticks());
}

int ca_prof_skip(int reason) {
    if (!ca_prof_init()) return 0;
    if (P.depth == 1 && P.capture) {
        P.skip = reason;
        return 0;
    }
    if (!P.depth) note_skip(reason, 1, ticks_to_us(prof_ticks()), 0);
    return 0;
}

/* Any thread. */
void ca_prof_coalesce(int reason) {
    if (reason == CA_PROF_SKIP_PUMP_BUSY) __atomic_add_fetch(&g_coalesced[0], 1u, __ATOMIC_RELAXED);
    else if (reason == CA_PROF_SKIP_FOLDED) __atomic_add_fetch(&g_coalesced[1], 1u, __ATOMIC_RELAXED);
}

void ca_prof_decline(const char *reason) {
    if (P.depth != 1 || !P.capture) return;
    P.f.declined = reason;
    P.out = CA_PROF_OUT_DECLINED;
}

void ca_prof_model(const char *reason) {
    if (P.depth == 1 && P.capture) P.f.model = reason;
}

void ca_prof_submodel(const char *reason) {
    if (P.depth == 1 && P.capture) P.f.submodel = reason;
}

void ca_prof_reuse(void) {
    if (P.depth == 1) P.f.reuse++;
}

void ca_prof_stale(void) {
    if (P.depth == 1) P.f.stale++;
}

void ca_prof_out(int out) {
    if (P.depth == 1 && P.capture) P.out = out;
}

void ca_prof_scene(uint32_t nodes, uint32_t draws, uint32_t fallback) {
    if (P.depth != 1) return;
    P.f.nodes = nodes;
    P.f.draws = draws;
    P.f.fallback = fallback;
}

void ca_prof_scene_id(uint32_t id) {
    if (P.depth == 1) P.f.scene = id;
}

void ca_prof_anim(void) {
    if (P.depth == 1) P.f.anim++;
}

void ca_prof_upload(uint64_t bytes) {
    if (P.depth != 1) return;
    P.f.uploads++;
    P.f.upload_bytes += bytes;
}

/* Async submit worker thread. */
void ca_prof_rpc(uint64_t start_ticks) {
    uint64_t end = prof_ticks();
    __atomic_store_n(&g_rpc_us, end > start_ticks ? ticks_to_us(end - start_ticks) : 0, __ATOMIC_RELEASE);
}

void ca_prof_tick_end(void) {
    if (!P.depth || --P.depth) return;
    uint64_t now = prof_ticks();
    switch_stage(P.stage, now);
    uint64_t now_us = ticks_to_us(now);
    uint64_t pre_us = ticks_to_us(P.acc[CA_PROF_ST_PRE]);
    if (!P.capture) {
        note_skip(CA_PROF_SKIP_NO_WINDOWS, 1, now_us, pre_us);
        return;
    }
    if (P.skip >= 0) {
        note_skip(P.skip, 1, now_us, pre_us);
        return;
    }
    ca_prof_frame *f = &P.f;
    f->t_ms = prof_wall_ms();
    f->seq = ++P.seq;
    f->gap_us = P.have_prev ? ticks_to_us(P.start - P.prev_start) : 0;
    P.prev_start = P.start;
    P.have_prev = 1;
    for (int i = 0; i < CA_PROF_ST_N; ++i) f->stage_us[i] = ticks_to_us(P.acc[i]);
    f->total_us = ticks_to_us(now - P.start);
    f->out = P.out;
    if (f->out != CA_PROF_OUT_NEW) f->scene = 0;
    f->rpc_us = __atomic_load_n(&g_rpc_us, __ATOMIC_ACQUIRE);
    /* A quiescent (idle) stretch is not a stall: the first scene after it
     * starts a new interval series instead of reporting the idle time. */
    uint64_t interval = 0;
    if (f->out == CA_PROF_OUT_NEW) {
        if (P.have_new && !P.idle_since_new) interval = ticks_to_us(P.start - P.last_new);
        P.last_new = P.start;
        P.have_new = 1;
        P.idle_since_new = 0;
    }
    char line[640];
    emit(line, ca_prof_format_frame(line, sizeof(line), f));
    P.frame_since_idle = 1;
    ca_prof_window_add(&P.win, f, interval);
    maybe_summary(now_us);
}

#ifdef CA_PROF_HOST
void ca_prof_test_reset(void) {
    uint8_t *p = (uint8_t *)&P;
    for (size_t i = 0; i < sizeof(P); ++i) p[i] = 0;
    g_coalesced[0] = g_coalesced[1] = 0;
    g_rpc_us = 0;
    ca_prof_state = 0;
}

void ca_prof_test_set_clock(uint64_t (*now_ns)(void)) { g_now_ns = now_ns ? now_ns : host_now_ns; }
#endif
