/* SPDX-License-Identifier: MIT */
#pragma once

#include <android/native_window.h>
#include <stdbool.h>
#include <stdint.h>
#include "abstract_listener.h"
#include "protocol.h"

/* Live IWC1 receiver state for the launcher's Status tab. */
struct scanout_stats {
    bool listening, active;     /* listener bound; a negotiated layer exists */
    struct listener_status listener;
    uint64_t generation;
    unsigned credits;
    uint32_t canvas_w, canvas_h;
    uint32_t ahb_w, ahb_h, ahb_stride, ahb_format; /* last accepted frame */
    uint64_t submitted, completed, declined, last_frame;
    double fps;                 /* accepted frames per second, ~0.5 s window */
    /* FrameTimeline markers (timing builds) */
    bool timing_build;
    int timing_scope, timing_display, timing_mode;
    int64_t timing_period_ns;
    bool timing_vote60, timing_voted;
    unsigned tagged, prefetched, inflight, late, timeouts, unavailable, untraced, wrong_display;
};

#ifdef IOSWINE_SCANOUT_TIMING
/* Owner Looper only. Physical=1, own-content private diagnostic=2; mode 0 revokes. */
void scanout_display(int scope, int display_id, int mode_id, int64_t period_ns, bool vote60);
#endif

#ifdef IOSWINE_AHB_SCANOUT
bool scanout_start(void); /* false if unavailable; does not replace an existing listener */
void scanout_stop(void);
/* Called under the server state lock. NULL revokes the current generation. */
void scanout_target(ANativeWindow *window, int32_t guest_pid, const isws_info_t *mapping);
void scanout_get_stats(struct scanout_stats *out);
/* Called once per generation, with no scanout lock held, after its first buffer is submitted. */
void scanout_set_first_frame_listener(void (*listener)(void));
#else
static inline void scanout_set_first_frame_listener(void (*listener)(void)) { (void)listener; }
static inline bool scanout_start(void) { return false; }
static inline void scanout_stop(void) {}
static inline void scanout_target(ANativeWindow *window, int32_t guest_pid, const isws_info_t *mapping) {
    (void)window; (void)guest_pid; (void)mapping;
}
static inline void scanout_get_stats(struct scanout_stats *out) {
    *out = (struct scanout_stats){0};
}
#endif
