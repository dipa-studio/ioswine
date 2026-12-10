/* SPDX-License-Identifier: MIT
 * The owner Looper lends its NEXT preferred timeline to an already imported
 * frame, once. At most one upcoming Choreographer VSYNC callback is armed
 * globally when tracing is enabled so 2-credit pipelined frames do not stall
 * waiting for an extra VSYNC. A token is never reused across frames, and any
 * prefetched/armed callback is invalidated on pause, mode/owner/generation
 * change, or deadline expiry. */
#define _GNU_SOURCE
#include "scanout_timing.h"
#include <android/log.h>
#include <android/trace.h>
#include <dlfcn.h>
#include <errno.h>
#include <inttypes.h>
#include <linux/sync_file.h>
#include <sys/ioctl.h>
#include <time.h>

/* Resolve even in an API 34 link: a timing build has no strong dependency
 * on the API 33 functions. No handwritten OS structs or private symbols. */
static struct {
    void (*post)(AChoreographer *, AChoreographer_vsyncCallback, void *);
    size_t (*length)(const AChoreographerFrameCallbackData *);
    size_t (*preferred)(const AChoreographerFrameCallbackData *);
    AVsyncId (*id)(const AChoreographerFrameCallbackData *, size_t);
    int64_t (*deadline)(const AChoreographerFrameCallbackData *, size_t);
    void (*timeline)(ASurfaceTransaction *, AVsyncId);
    void (*vote)(ASurfaceTransaction *, ASurfaceControl *, float, int8_t, int8_t);
} api;
#if defined(__ANDROID__) && __ANDROID_API__ >= 33
#define SIGNATURE(field, fn) _Static_assert(__builtin_types_compatible_p(__typeof__(api.field), __typeof__(&fn)), #fn)
SIGNATURE(post, AChoreographer_postVsyncCallback);
SIGNATURE(length, AChoreographerFrameCallbackData_getFrameTimelinesLength);
SIGNATURE(preferred, AChoreographerFrameCallbackData_getPreferredFrameTimelineIndex);
SIGNATURE(id, AChoreographerFrameCallbackData_getFrameTimelineVsyncId);
SIGNATURE(deadline, AChoreographerFrameCallbackData_getFrameTimelineDeadlineNanos);
SIGNATURE(timeline, ASurfaceTransaction_setFrameTimeline);
SIGNATURE(vote, ASurfaceTransaction_setFrameRateWithChangeStrategy);
_Static_assert(ANATIVEWINDOW_CHANGE_FRAME_RATE_ONLY_IF_SEAMLESS == 0, "API 31 seamless voting ABI");
#undef SIGNATURE
#endif

/* Use the trace analyzer's exact formatter; route its single API 33 call
 * through the checked libandroid symbol, including on minSdk 29. */
#define ASurfaceTransaction_setFrameTimeline api.timeline
#include "frame_marker.h"
#undef ASurfaceTransaction_setFrameTimeline

static pthread_once_t once = PTHREAD_ONCE_INIT;
static void load_api(void) {
#define LOAD(field, symbol) api.field = dlsym(RTLD_DEFAULT, #symbol)
    LOAD(post, AChoreographer_postVsyncCallback);
    LOAD(length, AChoreographerFrameCallbackData_getFrameTimelinesLength);
    LOAD(preferred, AChoreographerFrameCallbackData_getPreferredFrameTimelineIndex);
    LOAD(id, AChoreographerFrameCallbackData_getFrameTimelineVsyncId);
    LOAD(deadline, AChoreographerFrameCallbackData_getFrameTimelineDeadlineNanos);
    LOAD(timeline, ASurfaceTransaction_setFrameTimeline);
    LOAD(vote, ASurfaceTransaction_setFrameRateWithChangeStrategy);
#undef LOAD
}

static struct {
    struct timing_display display, pinned;
    AChoreographer *owner;
    AChoreographer_vsyncCallback callback;
    bool vote60, voted, changed;
    uint64_t generation;
    uintptr_t serial, wait_serial, outstanding, armed, waiting, wait_ticket;
    int64_t last_id, last_deadline;
    struct timing_token ready, result;
    pthread_cond_t cond;
    unsigned tagged, prefetched, unavailable, wrong_display, mode_change, timeout, late, invalid,
             untraced, partial, acquire_error, acquire_inflight;
} timing = {.cond = PTHREAD_COND_INITIALIZER};

static int64_t monotonic_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

static bool same_display(struct timing_display a, struct timing_display b) {
    return a.scope == b.scope && a.id == b.id && a.mode == b.mode && a.period_ns == b.period_ns;
}

static bool supported_physical_period(int64_t period_ns) {
    /* 60 Hz (~16.67 ms), 90 Hz (~11.11 ms), or 120 Hz (~8.33 ms, ~8.24 ms on zeus). */
    return (period_ns >= 16400000 && period_ns <= 16900000) ||
           (period_ns >= 10900000 && period_ns <= 11300000) ||
           (period_ns >= 8100000 && period_ns <= 8550000);
}

bool timing_display_eligible(struct timing_display d) {
    if (d.mode <= 0 || d.period_ns <= 0) return false;
    if (d.scope == TIMING_PRIVATE) return d.id > 0;
    return d.scope == TIMING_PHYSICAL && d.id == 0 && supported_physical_period(d.period_ns);
}

static bool eligible(struct timing_display d) {
    return timing_display_eligible(d);
}

void timing_display_changed(struct timing_display display, AChoreographer *owner, bool vote60) {
    pthread_once(&once, load_api);
    if (timing.pinned.mode && (!same_display(timing.pinned, display) || timing.owner != owner)) {
        timing.changed = true; /* never splice two modes/owners into one layer's measurement */
        timing.armed = 0;
        timing.ready = (struct timing_token){0};
        timing.last_deadline = 0;
        if (timing.waiting) ++timing.mode_change;
        timing.waiting = 0;
        timing.wait_ticket = 0;
        pthread_cond_broadcast(&timing.cond);
    } else if (!same_display(timing.display, display) || timing.owner != owner) {
        timing.armed = 0;
        timing.ready = (struct timing_token){0};
        timing.last_deadline = 0;
    }
    timing.display = display;
    timing.owner = owner;
    timing.vote60 = vote60;
}

void timing_begin(uint64_t generation) {
    timing.generation = generation;
    timing.pinned = (struct timing_display){0};
    timing.changed = timing.voted = false;
    timing.armed = 0;
    timing.wait_ticket = 0;
    timing.last_deadline = 0;
    timing.callback = NULL;
    timing.ready = (struct timing_token){0};
    timing.tagged = timing.prefetched = timing.unavailable = timing.wrong_display = timing.mode_change = 0;
    timing.timeout = timing.late = timing.invalid = timing.untraced = timing.partial = 0;
    timing.acquire_error = timing.acquire_inflight = 0;
}

void timing_end(void) {
    if (timing.waiting) ++timing.unavailable;
    if (timing.generation) __android_log_print(ANDROID_LOG_INFO, "ioswine-surface",
        "timeline generation=%016" PRIx64 " scope=%d display=%d mode=%d period=%" PRId64
        " tagged=%u prefetched=%u unavailable=%u wrong_display=%u changed=%u timeout=%u late=%u"
        " bad_token=%u untraced=%u partial=%u acquire_error=%u acquire_inflight=%u vote60=%d",
        timing.generation, timing.pinned.scope, timing.pinned.mode ? timing.pinned.id : -1,
        timing.pinned.mode, timing.pinned.period_ns, timing.tagged, timing.prefetched,
        timing.unavailable, timing.wrong_display, timing.mode_change, timing.timeout, timing.late,
        timing.invalid, timing.untraced, timing.partial, timing.acquire_error,
        timing.acquire_inflight, timing.voted);
    timing.generation = 0;
    timing.pinned = (struct timing_display){0};
    timing.armed = 0;
    timing.waiting = 0;
    timing.wait_ticket = 0;
    timing.last_deadline = 0;
    timing.callback = NULL;
    timing.ready = (struct timing_token){0};
    pthread_cond_broadcast(&timing.cond);
    /* Do not clear outstanding: the NDK cannot cancel a posted callback. A
     * delayed one can only retire its own ticket, never wake a successor. */
}

bool timing_full_scene(const struct iwsc_frame *f, uint32_t w, uint32_t h) {
    bool full = !f->crop.left && !f->crop.top && f->crop.right == f->width && f->crop.bottom == f->height &&
                !f->destination.left && !f->destination.top && f->destination.right == w && f->destination.bottom == h;
    if (!full) ++timing.partial;
    return full;
}

void timing_vote(ASurfaceTransaction *t, ASurfaceControl *layer) {
    if (!timing.voted && timing.vote60 && timing.display.scope == TIMING_PHYSICAL && timing.display.id == 0 &&
        timing.display.mode > 0 && api.vote) {
        api.vote(t, layer, 60.0f, ANATIVEWINDOW_FRAME_RATE_COMPATIBILITY_DEFAULT, 0 /* only if seamless */);
        timing.voted = true;
    }
}

/* A private 60 Hz virtual display on a 90/120 Hz host panel receives Choreographer
 * callbacks at the primary panel cadence (~11.11 ms / ~8.24 ms). Accepting an
 * intermediate sub-period token bunches adjacent frames into a sawtooth and leaves
 * too little GPU budget before its deadline. Detect a real sub-period step
 * ([period/4, 3*period/4]) relative to a fresh last accepted deadline and re-arm
 * the single global callback slot for the full-period beat. After an idle gap
 * (> 1 full period past last_deadline), do not treat the first burst frame as
 * sub-period so swipe/menu bursts start immediately without stalling. */
bool timing_is_sub_period(struct timing_display d, int64_t last_deadline, int64_t deadline, int64_t now) {
    if (d.scope != TIMING_PRIVATE || d.period_ns <= 0 || last_deadline <= 0 || deadline <= now)
        return false;
    if (now - last_deadline > d.period_ns)
        return false;
    int64_t step = deadline - last_deadline;
    return step >= d.period_ns / 4 && step <= (d.period_ns * 3) / 4;
}

static bool sub_period_vsync(int64_t deadline, int64_t now) {
    return timing_is_sub_period(timing.display, timing.last_deadline, deadline, now);
}

/* Compute the minimum remaining time before a prefetched deadline so it neither
 * expires before timing_mark() nor causes App Deadline Missed on an in-flight GPU
 * buffer. Scales cleanly across 60 Hz (16.67 ms), 90 Hz (11.11 ms), and 120 Hz
 * (8.33 ms / ~8.24 ms on zeus), inspecting SYNC_IOC_FILE_INFO only in the narrow
 * band where fence completion decides whether to accept or defer the token. */
int64_t timing_prefetch_margin_ns(struct timing_display d, int acquire, int64_t remaining_ns) {
    int64_t period = d.period_ns > 0 ? d.period_ns : 16666667;
    int64_t signaled_margin = period / 6;
    if (signaled_margin > 2000000) signaled_margin = 2000000;
    if (signaled_margin < 1000000) signaled_margin = 1000000;

    int64_t inflight_margin = signaled_margin;
    bool private60 = d.scope == TIMING_PRIVATE && period >= 16000000;
    if (private60) {
        inflight_margin = 5500000;
    } else if (acquire >= 0) {
        int64_t quarter = period / 4;
        if (quarter > inflight_margin) inflight_margin = quarter;
    }

    if (acquire >= 0 && remaining_ns > signaled_margin && remaining_ns <= inflight_margin) {
        struct sync_file_info info = {0};
        if (!ioctl(acquire, SYNC_IOC_FILE_INFO, &info) && info.status > 0)
            return signaled_margin;
    }
    return inflight_margin;
}

void timing_prefetch(AChoreographer_vsyncCallback callback) {
    if (!timing.generation || timing.changed || !timing.owner || !api.post || !api.length ||
        !api.preferred || !api.id || !api.deadline || !api.timeline || !eligible(timing.display) ||
        !ATrace_isEnabled() || timing.outstanding || timing.ready.id > 0 || timing.serial == UINTPTR_MAX)
        return;
    timing.callback = callback;
    uintptr_t ticket = ++timing.serial;
    timing.outstanding = timing.armed = ticket;
    api.post(timing.owner, callback, (void *)ticket);
}

bool timing_next(pthread_mutex_t *lock, AChoreographer_vsyncCallback callback,
                 int acquire, struct timing_token *token) {
    if (!timing.owner || !api.post || !api.length || !api.preferred || !api.id || !api.deadline || !api.timeline) {
        timing.ready = (struct timing_token){0};
        ++timing.unavailable;
        return false;
    }
    if (timing.changed) { timing.ready = (struct timing_token){0}; ++timing.mode_change; return false; }
    if (!eligible(timing.display)) { timing.ready = (struct timing_token){0}; ++timing.wrong_display; return false; }
    if (!ATrace_isEnabled()) { timing.ready = (struct timing_token){0}; ++timing.untraced; return false; }
    timing.callback = callback;
    int64_t now = monotonic_ns();
    if (timing.last_deadline > 0 && timing.display.period_ns > 0 &&
        now - timing.last_deadline > timing.display.period_ns) {
        /* Idle gap (> 1 refresh since the previous deadline): clear stale phase
         * so a sudden swipe/menu burst latches onto the next VSYNC cleanly. */
        timing.last_deadline = 0;
    }
    if (timing.ready.id > 0) {
        struct timing_token ready = timing.ready;
        timing.ready = (struct timing_token){0};
        int64_t remaining_ns = ready.deadline - now;
        int64_t margin_ns = timing_prefetch_margin_ns(timing.display, acquire, remaining_ns);
        if (ready.id > timing.last_id && remaining_ns > margin_ns) {
            timing.pinned = timing.display;
            timing.last_id = ready.id;
            *token = ready;
            ++timing.prefetched;
            return true;
        }
        /* Expired, nearly expired, or superseded prefetched token: never reuse, fall back to a fresh VSYNC. */
        if (ready.id > timing.last_id) timing.last_id = ready.id;
    }
    uintptr_t ticket = timing.armed;
    if (ticket) {
        if (ticket != timing.outstanding) { ++timing.unavailable; return false; }
    } else {
        if (timing.outstanding || timing.serial == UINTPTR_MAX) { ++timing.unavailable; return false; }
        ticket = ++timing.serial;
        timing.outstanding = timing.armed = ticket;
        api.post(timing.owner, callback, (void *)ticket);
    }
    timing.pinned = timing.display;
    uintptr_t wait_id = ++timing.wait_serial;
    if (!wait_id) wait_id = ++timing.wait_serial;
    timing.waiting = wait_id;
    timing.wait_ticket = ticket;
    timing.result = (struct timing_token){0};
    int64_t until = monotonic_ns() + 50000000; /* at most 50 ms on the reader; never on an Activity thread */
    struct timespec ts = {until / 1000000000, until % 1000000000};
    while (timing.waiting == wait_id && !timing.result.id) {
#ifdef __ANDROID__
        int status = pthread_cond_timedwait_monotonic_np(&timing.cond, lock, &ts);
#else
        int status = pthread_cond_clockwait(&timing.cond, lock, CLOCK_MONOTONIC, &ts);
#endif
        if (status) {
            ++timing.timeout;
            if (timing.armed == timing.wait_ticket) timing.armed = 0;
            timing.waiting = 0;
            timing.wait_ticket = 0;
            break;
        }
    }
    bool valid = timing.waiting == wait_id && timing.result.id > 0;
    if (valid) *token = timing.result;
    timing.waiting = 0;
    timing.wait_ticket = 0;
    return valid;
}

void timing_vsync(uintptr_t ticket, const AChoreographerFrameCallbackData *data) {
    if (ticket != timing.outstanding) return;
    timing.outstanding = 0;
    bool waited = timing.waiting != 0 && ticket == timing.wait_ticket;
    bool armed = ticket == timing.armed;
    if (armed) timing.armed = 0;
    if (!waited && !armed) return;
    size_t preferred = api.preferred(data);
    struct timing_token token = {.id = -1};
    if (preferred < api.length(data)) {
        token.id = api.id(data, preferred);
        token.deadline = api.deadline(data, preferred);
    }
    int64_t now = monotonic_ns();
    if (token.id > 0 && token.id > timing.last_id && sub_period_vsync(token.deadline, now) &&
        timing.owner && timing.callback && api.post && ATrace_isEnabled() && !timing.changed &&
        timing.serial != UINTPTR_MAX) {
        /* Consume this intermediate sub-period VSYNC without advancing
         * last_deadline, then re-arm the single global callback for the next beat. */
        timing.last_id = token.id;
        uintptr_t next = ++timing.serial;
        timing.outstanding = timing.armed = next;
        if (waited) timing.wait_ticket = next;
        api.post(timing.owner, timing.callback, (void *)next);
        return;
    }
    if (waited) {
        if (token.id <= 0 || token.id <= timing.last_id) { ++timing.invalid; token.id = -1; }
        else timing.last_id = token.id;
        timing.result = token;
        pthread_cond_signal(&timing.cond);
    } else {
        if (token.id <= 0 || token.id <= timing.last_id) {
            ++timing.invalid;
        } else if (ATrace_isEnabled() && token.deadline > now) {
            timing.ready = token;
        } else {
            timing.last_id = token.id;
        }
    }
}

bool timing_mark(ASurfaceTransaction *t, const struct iwsc_frame *f, struct timing_token token, int acquire) {
    if (token.id <= 0) return false;
    bool inflight = false;
    if (acquire >= 0) {
        struct sync_file_info info = {0};
        /* Healthy in-flight Vulkan acquire fences have status == 0; SurfaceFlinger
         * waits on them before latching and FrameTimeline records actual completion.
         * Reject only invalid fds or signaled error fences (status < 0). */
        if (ioctl(acquire, SYNC_IOC_FILE_INFO, &info) || info.status < 0) { ++timing.acquire_error; return false; }
        inflight = info.status == 0;
    }
    if (token.deadline <= monotonic_ns()) { ++timing.late; return false; }
    if (!ATrace_isEnabled()) { ++timing.untraced; return false; }
    iw_mark_buffer(t, token.id, f->h.generation, f->h.frame, timing.pinned.id,
                   f->width, f->height, f->stride_px, timing.pinned.period_ns);
    timing.last_deadline = token.deadline;
    if (inflight) ++timing.acquire_inflight;
    ++timing.tagged;
    return true;
}

void timing_get_stats(struct timing_stats *out) {
    *out = (struct timing_stats){
        .display = timing.display, .vote60 = timing.vote60, .voted = timing.voted,
        .tagged = timing.tagged, .prefetched = timing.prefetched,
        .acquire_inflight = timing.acquire_inflight, .late = timing.late, .timeout = timing.timeout,
        .unavailable = timing.unavailable, .untraced = timing.untraced, .wrong_display = timing.wrong_display,
    };
}
