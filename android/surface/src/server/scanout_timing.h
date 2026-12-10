/* SPDX-License-Identifier: MIT */
#pragma once
#include <android/choreographer.h>
#include <android/surface_control.h>
#include <pthread.h>
#include <stdbool.h>
#include "scanout_wire.h"

enum timing_scope { TIMING_PHYSICAL = 1, TIMING_PRIVATE = 2 };
struct timing_display {
    int scope, id, mode;
    int64_t period_ns;
};
struct timing_token { int64_t id, deadline; };

/* scanout.c serializes these calls with its own mutex. At most one upcoming
 * Choreographer VSYNC callback is armed globally when tracing is active; only
 * the socket reader waits, releasing that mutex. Never reuse a VSYNC ID. */
void timing_display_changed(struct timing_display display, AChoreographer *owner, bool vote60);
void timing_begin(uint64_t generation);
void timing_end(void);
void timing_vote(ASurfaceTransaction *t, ASurfaceControl *layer);
bool timing_next(pthread_mutex_t *lock, AChoreographer_vsyncCallback callback,
                 int acquire, struct timing_token *token);
void timing_prefetch(AChoreographer_vsyncCallback callback);
void timing_vsync(uintptr_t ticket, const AChoreographerFrameCallbackData *data);
bool timing_mark(ASurfaceTransaction *t, const struct iwsc_frame *f, struct timing_token token, int acquire);
bool timing_full_scene(const struct iwsc_frame *f, uint32_t canvas_w, uint32_t canvas_h);
/* Counters of the current (or last) generation, under the same mutex. */
struct timing_stats {
    struct timing_display display;
    bool vote60, voted;
    unsigned tagged, prefetched, acquire_inflight, late, timeout, unavailable, untraced, wrong_display;
};
void timing_get_stats(struct timing_stats *out);

/* Pure pacing helpers exposed for deterministic host unit tests. */
bool timing_display_eligible(struct timing_display display);
int64_t timing_prefetch_margin_ns(struct timing_display display, int acquire, int64_t remaining_ns);
bool timing_is_sub_period(struct timing_display display, int64_t last_deadline, int64_t deadline, int64_t now);
