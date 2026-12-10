/* SPDX-License-Identifier: MIT */
#pragma once
#include <stddef.h>
#include <stdint.h>

/* Opt-in guest CA frame profiler (IOSWINE_CA_PROFILE=1). One "[ca-prof]" line
 * per snapshot tick that reached ca_layer_capture, rate-limited "[ca-prof]
 * skip" lines for ticks that did not, and a "[ca-prof-sum]" line per second.
 * Stage times are exclusive: entering a nested stage pauses the outer one.
 * All hooks are main-thread only except CA_PROF_COALESCE and CA_PROF_RPC.
 * Off (the default) every hook is a load and a not-taken branch.
 * tools/ca_prof_report.py parses the output. */

enum {
    CA_PROF_ST_PRE,    /* tick before capture: windows, CATransaction flush, layout */
    CA_PROF_ST_WALK,   /* scene build: layer tree read and draw emission */
    CA_PROF_ST_ENCODE, /* paint resolution, texture cache, scene diff/finalize */
    CA_PROF_ST_RASTER, /* CPU drawInContext:/renderInContext: (text, masks, fallback subtrees) */
    CA_PROF_ST_PIX,    /* texture pixel production: images, paths, borders, IOSurface reads */
    CA_PROF_ST_UPLOAD, /* texture upload round trips to metal-helper */
    CA_PROF_ST_SUBMIT, /* scene submit: synchronous RPC or async enqueue */
    CA_PROF_ST_WAIT,   /* blocked on the async submit worker (helper credit) */
    CA_PROF_ST_POST,   /* tick after capture: animation probe */
    CA_PROF_ST_N
};
enum { CA_PROF_SRC_PUMP, CA_PROF_SRC_DISPLAYLINK, CA_PROF_SRC_COMMIT };
enum { CA_PROF_OUT_NONE, CA_PROF_OUT_NEW, CA_PROF_OUT_SAME, CA_PROF_OUT_DECLINED, CA_PROF_OUT_RECONFIG };
enum {
    CA_PROF_SKIP_IDLE,       /* pump tick without damage, link fire or animation */
    CA_PROF_SKIP_NO_WINDOWS, /* tick ended before reaching capture */
    CA_PROF_SKIP_BACKOFF,    /* capture retry_at after a decline */
    CA_PROF_SKIP_REENTRANT,  /* capture entered from its own renderInContext: */
    CA_PROF_SKIP_STOPPED,    /* presenter reports the surface stopped */
    CA_PROF_SKIP_SCANOUT,    /* scanout target not configured yet */
    CA_PROF_SKIP_PUMP_BUSY,  /* pump wake dropped: previous pump tick not yet run on main */
    CA_PROF_SKIP_FOLDED,     /* frame request folded into an already owed tick */
    CA_PROF_SKIP_PRESENTER,  /* every presenter credit held until the next latch */
    CA_PROF_SKIP_N
};

#define CA_PROF_WIN_MAX 256u

typedef struct {
    uint64_t t_ms, seq, gap_us, total_us, upload_bytes, rpc_us;
    uint64_t stage_us[CA_PROF_ST_N];
    uint32_t uploads, nodes, draws, fallback, anim, scene, coalesced, reuse, stale;
    int src, out;
    const char *declined;
    const char *model; /* presentation scene rejected; committed model values shown */
    const char *submodel; /* one subtree drawn with fewer presentation values, the rest animated */
} ca_prof_frame;

typedef struct {
    uint64_t start_us;
    uint32_t lines, new_frames, declines, fallback_frames, n_iv, n_tick;
    uint64_t max_iv_us, max_tick_us, wait_us, upload_bytes;
    uint64_t main_us, raster_us; /* main-thread capture time: whole ticks / CPU raster stage */
    uint32_t stale;
    uint32_t skips[CA_PROF_SKIP_N];
    uint32_t iv_us[CA_PROF_WIN_MAX];
    uint32_t tick_us[CA_PROF_WIN_MAX];
} ca_prof_window;

#define CA_PROF_API __attribute__((visibility("hidden")))

/* Pure helpers (host tested). */
CA_PROF_API size_t ca_prof_format_frame(char *buf, size_t cap, const ca_prof_frame *f);
CA_PROF_API size_t ca_prof_format_skip(char *buf, size_t cap, uint64_t t_ms, int reason, uint32_t n,
                                       uint64_t pre_us);
CA_PROF_API size_t ca_prof_format_summary(char *buf, size_t cap, ca_prof_window *w, uint64_t now_us,
                                          uint64_t t_ms);
CA_PROF_API void ca_prof_window_reset(ca_prof_window *w, uint64_t now_us);
/* interval_us: time since the previous new scene, 0 if none. */
CA_PROF_API void ca_prof_window_add(ca_prof_window *w, const ca_prof_frame *f, uint64_t interval_us);
/* Nearest-rank percentile; sorts v in place. */
CA_PROF_API uint32_t ca_prof_percentile(uint32_t *v, uint32_t n, unsigned pct);
CA_PROF_API const char *ca_prof_skip_name(int reason);

/* Runtime. */
extern int ca_prof_state CA_PROF_API; /* 0 = not read yet, 1 = off, 2 = on */
CA_PROF_API int ca_prof_init(void);
CA_PROF_API void ca_prof_tick_begin(int src);
CA_PROF_API void ca_prof_tick_end(void);
CA_PROF_API void ca_prof_capture_begin(void);
CA_PROF_API void ca_prof_capture_end(int ret);
CA_PROF_API int ca_prof_enter(int stage);
CA_PROF_API void ca_prof_leave(int token);
CA_PROF_API int ca_prof_skip(int reason);
CA_PROF_API void ca_prof_coalesce(int reason);
CA_PROF_API void ca_prof_decline(const char *reason);
CA_PROF_API void ca_prof_model(const char *reason);
CA_PROF_API void ca_prof_submodel(const char *reason);
CA_PROF_API void ca_prof_reuse(void);
CA_PROF_API void ca_prof_stale(void);
CA_PROF_API void ca_prof_out(int out);
CA_PROF_API void ca_prof_scene(uint32_t nodes, uint32_t draws, uint32_t fallback);
CA_PROF_API void ca_prof_scene_id(uint32_t id);
CA_PROF_API void ca_prof_anim(void);
CA_PROF_API void ca_prof_upload(uint64_t bytes);
CA_PROF_API uint64_t ca_prof_ticks(void);
CA_PROF_API void ca_prof_rpc(uint64_t start_ticks);
#ifdef CA_PROF_HOST
CA_PROF_API void ca_prof_test_reset(void);
CA_PROF_API void ca_prof_test_set_clock(uint64_t (*now_ns)(void));
#endif

/* Host builds of the instrumented files that do not link ca_prof.c. */
#if !defined(CA_PROF_HOST) && \
    (defined(SNAPSHOT_HOST_TEST) || defined(CA_LAYER_CAPTURE_TEST) || defined(CA_LAYER_TRANSPORT_TEST))
#define CA_PROF_ON() 0
#define CA_PROF_TICK_BEGIN(src) ((void)(src))
#define CA_PROF_TICK_END() ((void)0)
#define CA_PROF_CAPTURE_BEGIN() ((void)0)
#define CA_PROF_CAPTURE_END(ret) ((void)(ret))
#define CA_PROF_ENTER(stage) (-1)
#define CA_PROF_LEAVE(token) ((void)(token))
#define CA_PROF_SKIP(reason) 0
#define CA_PROF_COALESCE(reason) ((void)0)
#define CA_PROF_DECLINE(reason) ((void)(reason))
#define CA_PROF_MODEL(reason) ((void)(reason))
#define CA_PROF_SUBMODEL(reason) ((void)(reason))
#define CA_PROF_REUSE() ((void)0)
#define CA_PROF_STALE() ((void)0)
#define CA_PROF_OUT(out) ((void)0)
#define CA_PROF_SCENE(nodes, draws, fallback) ((void)0)
#define CA_PROF_SCENE_ID(id) ((void)0)
#define CA_PROF_ANIM() ((void)0)
#define CA_PROF_UPLOAD(bytes) ((void)0)
#define CA_PROF_NOW() ((uint64_t)0)
#define CA_PROF_RPC(start) ((void)(start))
#else
#define CA_PROF_ON() (ca_prof_state == 2)
#define CA_PROF_TICK_BEGIN(src) do { if (ca_prof_state != 1) ca_prof_tick_begin(src); } while (0)
#define CA_PROF_TICK_END() do { if (CA_PROF_ON()) ca_prof_tick_end(); } while (0)
#define CA_PROF_CAPTURE_BEGIN() do { if (CA_PROF_ON()) ca_prof_capture_begin(); } while (0)
#define CA_PROF_CAPTURE_END(ret) do { if (CA_PROF_ON()) ca_prof_capture_end(ret); } while (0)
#define CA_PROF_ENTER(stage) (CA_PROF_ON() ? ca_prof_enter(stage) : -1)
#define CA_PROF_LEAVE(token) do { if ((token) >= 0) ca_prof_leave(token); } while (0)
/* Evaluates to 0 so capture can `return CA_PROF_SKIP(...)`. */
#define CA_PROF_SKIP(reason) (ca_prof_state != 1 ? ca_prof_skip(reason) : 0)
#define CA_PROF_COALESCE(reason) \
    do { if (__atomic_load_n(&ca_prof_state, __ATOMIC_RELAXED) == 2) ca_prof_coalesce(reason); } while (0)
#define CA_PROF_DECLINE(reason) do { if (CA_PROF_ON()) ca_prof_decline(reason); } while (0)
#define CA_PROF_MODEL(reason) do { if (CA_PROF_ON()) ca_prof_model(reason); } while (0)
#define CA_PROF_SUBMODEL(reason) do { if (CA_PROF_ON()) ca_prof_submodel(reason); } while (0)
#define CA_PROF_REUSE() do { if (CA_PROF_ON()) ca_prof_reuse(); } while (0)
#define CA_PROF_STALE() do { if (CA_PROF_ON()) ca_prof_stale(); } while (0)
#define CA_PROF_OUT(out) do { if (CA_PROF_ON()) ca_prof_out(out); } while (0)
#define CA_PROF_SCENE(nodes, draws, fallback) do { if (CA_PROF_ON()) ca_prof_scene(nodes, draws, fallback); } while (0)
#define CA_PROF_SCENE_ID(id) do { if (CA_PROF_ON()) ca_prof_scene_id(id); } while (0)
#define CA_PROF_ANIM() do { if (CA_PROF_ON()) ca_prof_anim(); } while (0)
#define CA_PROF_UPLOAD(bytes) do { if (CA_PROF_ON()) ca_prof_upload(bytes); } while (0)
#define CA_PROF_NOW() (__atomic_load_n(&ca_prof_state, __ATOMIC_RELAXED) == 2 ? ca_prof_ticks() : (uint64_t)0)
#define CA_PROF_RPC(start) do { if (start) ca_prof_rpc(start); } while (0)
#endif
