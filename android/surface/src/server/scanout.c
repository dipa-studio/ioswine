/* SPDX-License-Identifier: MIT
 * One compositor child of a live ISWS window. No pixel mapping or conversion.
 * The reader owns its socket; Activity/v1 teardown can revoke it with shutdown.
 * Fixed callback slots outlive Activity recreation; one credit unless both
 * peers negotiate two. The grant is separate from the displaced buffer's release. */
#define _GNU_SOURCE
#include "scanout.h"
#include "scanout_wire.h"

#include <android/hardware_buffer.h>
#include <android/log.h>
#include <android/surface_control.h>
#include <errno.h>
#include <dlfcn.h>
#include <inttypes.h>
#include <linux/sync_file.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#ifdef IOSWINE_SCANOUT_TIMING
#include "scanout_timing.h"
#endif
#ifdef IOSWINE_SCANOUT_PHASES
#ifdef IOSWINE_SCANOUT_TIMING
#error "The passive receiver must not wait for a FrameTimeline callback"
#endif
#include "scanout_phases.h"
#endif

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "ioswine-surface", __VA_ARGS__)
#define SCAN_USAGE (AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE | AHARDWAREBUFFER_USAGE_GPU_COLOR_OUTPUT | \
                    AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY)

struct submission {
    uint64_t generation, frame, previous;
#ifdef IOSWINE_SCANOUT_PHASES
    unsigned phase_slot;
#endif
};

typedef void (*set_backpressure_fn)(ASurfaceTransaction *, ASurfaceControl *, bool);
#if defined(__ANDROID__) && __ANDROID_API__ >= 31
_Static_assert(__builtin_types_compatible_p(set_backpressure_fn, __typeof__(&ASurfaceTransaction_setEnableBackPressure)),
               "Android API 31 backpressure signature");
#endif

static struct {
    pthread_mutex_t lock;
    pthread_t reader;
    int listener, peer;
    bool reader_alive;
    struct listener_status listen_status;
    ANativeWindow *window;
    int32_t guest_pid;
#ifdef IOSWINE_SCANOUT_PHASES
    unsigned receiving; /* socket reader only; separate from the submitted transaction */
#endif
    isws_info_t map;
    ASurfaceControl *layer;
    uint64_t generation, last_frame;
    bool detached;
    unsigned credits;
    bool backpressure_latched;
    pthread_cond_t first_latch;
    set_backpressure_fn set_backpressure;
    struct submission pending[2]; /* owned until each OnComplete, never reset by disconnect */
    /* Status counters only; never consulted for flow control. */
    uint64_t submitted, completed, declined;
    uint32_t ahb_w, ahb_h, ahb_stride, ahb_format;
    int64_t fps_t0, fps_last;
    uint64_t fps_n;
    double fps;
} s = {.lock = PTHREAD_MUTEX_INITIALIZER, .first_latch = PTHREAD_COND_INITIALIZER, .listener = -1, .peer = -1};

union packet {
    struct iwsc_header h;
    struct iwsc_hello hello;
    struct iwsc_frame frame;
};

static bool send_reply(int fd, struct iwsc_reply r, const int *fds, unsigned count) {
    r.h.magic = IWSC_MAGIC;
    r.h.fd_count = count;
    struct iovec iov = {&r, sizeof(r)};
    struct msghdr m = {.msg_iov = &iov, .msg_iovlen = 1};
    union { struct cmsghdr align; char bytes[CMSG_SPACE(2 * sizeof(int))]; } control;
    if (count) {
        m.msg_control = control.bytes;
        m.msg_controllen = CMSG_SPACE(count * sizeof(int));
        struct cmsghdr *c = CMSG_FIRSTHDR(&m);
        c->cmsg_level = SOL_SOCKET;
        c->cmsg_type = SCM_RIGHTS;
        c->cmsg_len = CMSG_LEN(count * sizeof(int));
        memcpy(CMSG_DATA(c), fds, count * sizeof(int));
    }
    return TEMP_FAILURE_RETRY(sendmsg(fd, &m, MSG_NOSIGNAL | MSG_DONTWAIT)) == sizeof(r);
}

/* Close every SCM_RIGHTS descriptor we receive, including those delivered with
 * MSG_CTRUNC. Keep at most one acquire fd when reading a control packet. The
 * peek at the opaque NDK packet receives independent temporary fd references. */
static ssize_t receive(int fd, void *bytes, size_t cap, bool peek, int *acquire) {
    enum { MAX_HANDLE_FDS = 16 };
    union { struct cmsghdr align; char bytes[CMSG_SPACE(MAX_HANDLE_FDS * sizeof(int))]; } control;
    struct iovec iov = {bytes, cap};
    struct msghdr m = {.msg_iov = &iov, .msg_iovlen = 1,
                       .msg_control = control.bytes, .msg_controllen = sizeof(control.bytes)};
    ssize_t n = TEMP_FAILURE_RETRY(recvmsg(fd, &m, MSG_CMSG_CLOEXEC | (peek ? MSG_PEEK : 0)));
    if (n < 0) return -1;
    unsigned count = 0;
    bool valid = n > 0 && !(m.msg_flags & (MSG_CTRUNC | MSG_TRUNC));
    for (struct cmsghdr *c = CMSG_FIRSTHDR(&m); c; c = CMSG_NXTHDR(&m, c)) {
        if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS || c->cmsg_len < CMSG_LEN(0)) {
            valid = false;
            continue;
        }
        size_t size = c->cmsg_len - CMSG_LEN(0);
        if (size % sizeof(int)) valid = false;
        for (size_t i = 0; i < size / sizeof(int); i++) {
            int got;
            memcpy(&got, CMSG_DATA(c) + i * sizeof(int), sizeof(got));
            if (acquire && count == 0) *acquire = got;
            else close(got);
            ++count;
        }
    }
    if (peek) return valid && count >= 1 && count <= MAX_HANDLE_FDS ? n : -1;
    const struct iwsc_header *h = bytes;
    if (!valid || (size_t)n < sizeof(*h) || h->magic != IWSC_MAGIC || h->fd_count != count || count > 1)
        return -1; /* caller still owns *acquire on failure */
    return n;
}

static bool readable(int fd, int timeout_ms) {
    struct pollfd p = {.fd = fd, .events = POLLIN};
    return TEMP_FAILURE_RETRY(poll(&p, 1, timeout_ms)) == 1 && (p.revents & POLLIN);
}

static bool trusted_uid(uid_t uid) {
    return uid == 0 || uid == geteuid();
}

/* Only platform-produced AHB records from the trusted helper are valid here.
 * Preserve the record boundary and bound both data and FDs before calling the
 * public importer. The NDK owns the vendor handle/FDs; never unpack gralloc. */
static AHardwareBuffer *receive_buffer(int fd) {
    char metadata[16384];
    if (!readable(fd, 2000) || receive(fd, metadata, sizeof(metadata), true, NULL) <= 0) return NULL;
    AHardwareBuffer *buffer = NULL;
    return AHardwareBuffer_recvHandleFromUnixSocket(fd, &buffer) == 0 ? buffer : NULL;
}

static void revoke_locked(void) {
#ifdef IOSWINE_SCANOUT_TIMING
    timing_end();
#endif
    if (s.peer >= 0) shutdown(s.peer, SHUT_RDWR);
    s.peer = -1;
    s.generation = s.last_frame = 0;
    s.credits = 0;
    s.backpressure_latched = false;
    pthread_cond_broadcast(&s.first_latch);
    if (s.layer) {
        /* Releasing a SurfaceControl alone does not remove it from its parent. */
        if (!s.detached) {
            ASurfaceTransaction *t = ASurfaceTransaction_create();
            ASurfaceTransaction_reparent(t, s.layer, NULL);
            ASurfaceTransaction_apply(t);
            ASurfaceTransaction_delete(t);
        }
        ASurfaceControl_release(s.layer);
        s.layer = NULL;
    }
    s.detached = false;
}

bool scanout_update_target(ANativeWindow *window, int32_t pid, const isws_info_t *map) {
    bool revoked = false;
    pthread_mutex_lock(&s.lock);
    if (s.listener >= 0 && (s.window != window || s.guest_pid != pid ||
                            (map && memcmp(map, &s.map, sizeof(*map))))) {
        revoked = s.generation != 0;
        if (revoked)
            LOGI("scanout revoke generation=%" PRIu64 " last=%" PRIu64 " target=%s window_changed=%d pid_changed=%d",
                 s.generation, s.last_frame, window ? "mapped" : "unavailable", s.window != window, s.guest_pid != pid);
        revoke_locked(); /* old pixels cannot reappear on a new window or over the launcher */
        if (window) ANativeWindow_acquire(window);
        if (s.window) ANativeWindow_release(s.window);
        s.window = window;
        s.guest_pid = pid;
        s.map = map ? *map : (isws_info_t){0};
    }
    pthread_mutex_unlock(&s.lock);
    return revoked;
}

void scanout_target(ANativeWindow *window, int32_t pid, const isws_info_t *map) {
    (void)scanout_update_target(window, pid, map);
}

static bool negotiate(int fd, const struct iwsc_hello *hello) {
    if (hello->h.op != IWSC_HELLO || hello->h.generation || hello->h.frame || hello->h.fd_count ||
        (hello->h.value & ~IWSC_TWO_CREDITS) != IWSC_AHB || !hello->guest_pid || !hello->width || !hello->height ||
        hello->width > IWSC_MAX_DIM || hello->height > IWSC_MAX_DIM ||
        hello->format != AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM) return false;
    AHardwareBuffer_Desc desc = {.width = hello->width, .height = hello->height, .layers = 1,
                                 .format = hello->format, .usage = SCAN_USAGE};
    uint64_t generation;
    if (!AHardwareBuffer_isSupported(&desc) || getentropy(&generation, sizeof(generation)) || !generation)
        return false;

    pthread_mutex_lock(&s.lock);
    bool two = (hello->h.value & IWSC_TWO_CREDITS) && s.set_backpressure;
    uint32_t capabilities = IWSC_AHB | (two ? IWSC_TWO_CREDITS : 0);
    bool ready = s.peer == fd && s.window && (uint32_t)s.guest_pid == hello->guest_pid &&
                 !s.pending[0].generation && !s.pending[1].generation;
    char name[48];
    snprintf(name, sizeof(name), "ioswine-metal-%016" PRIx64, generation);
    if (ready) s.layer = ASurfaceControl_createFromWindow(s.window, name);
    ready = ready && s.layer;
    if (ready) {
        s.generation = generation;
        s.credits = two ? 2 : 1;
#ifdef IOSWINE_SCANOUT_TIMING
        timing_begin(generation);
#endif
        struct iwsc_reply r = {.h = {.op = IWSC_READY, .value = capabilities, .generation = generation},
                               .canvas_width = s.map.client_w, .canvas_height = s.map.client_h};
        ready = send_reply(fd, r, NULL, 0);
        if (ready) LOGI("scanout ready layer=%s guest=%u canvas=%ux%u credits=%u", name, hello->guest_pid,
                        r.canvas_width, r.canvas_height, s.credits);
    }
    pthread_mutex_unlock(&s.lock);
    return ready;
}

static bool inside(struct iwsc_rect r, uint32_t w, uint32_t h) {
    return r.left < r.right && r.right <= w && r.top < r.bottom && r.bottom <= h;
}

static bool valid_frame(const struct iwsc_frame *f, const struct iwsc_hello *offer, int fence) {
    if (f->h.value || f->width != offer->width || f->height != offer->height || f->format != offer->format ||
        f->planes != 1 || f->offset || f->modifier != IWSC_OPAQUE_MODIFIER || f->stride_px < f->width ||
        (uint64_t)f->stride_px * f->height * 4 > IWSC_MAX_BYTES || !inside(f->crop, f->width, f->height))
        return false;
    if (fence < 0) return true;
    struct sync_file_info info = {0}; /* query only the fixed-size sync_file header */
    return ioctl(fence, SYNC_IOC_FILE_INFO, &info) == 0 && info.status >= 0;
}

static bool matches_buffer(const struct iwsc_frame *f, AHardwareBuffer *buffer) {
    AHardwareBuffer_Desc d;
    AHardwareBuffer_describe(buffer, &d);
    return d.width == f->width && d.height == f->height && d.format == f->format && d.layers == 1 &&
           d.stride == f->stride_px && (d.usage & SCAN_USAGE) == SCAN_USAGE &&
           !(d.usage & AHARDWAREBUFFER_USAGE_PROTECTED_CONTENT);
}

/* isws_dest_rect includes exactly the same measured insets, portrait gesture
 * exclusion and letterbox rounding used by INFO and the touch mapper. */
static int32_t edge(uint32_t pos, uint32_t size, int32_t lo, int32_t hi) {
    return lo + (int32_t)(((int64_t)pos * (hi - lo) + size / 2) / size);
}

static bool destination_locked(struct iwsc_rect r, ARect *dest) {
    if (!inside(r, s.map.client_w, s.map.client_h)) return false;
    ARect bounds;
    isws_dest_rect(&s.map, &bounds.left, &bounds.top, &bounds.right, &bounds.bottom);
    *dest = (ARect){edge(r.left, s.map.client_w, bounds.left, bounds.right),
                    edge(r.top, s.map.client_h, bounds.top, bounds.bottom),
                    edge(r.right, s.map.client_w, bounds.left, bounds.right),
                    edge(r.bottom, s.map.client_h, bounds.top, bounds.bottom)};
    return dest->left < dest->right && dest->top < dest->bottom;
}

/* The stats accessor requires the layer to be present in the set. Missing
 * stats is not equivalent to a signaled (-1) previous release fence. */
static bool send_completion_locked(const struct submission *p, ASurfaceTransactionStats *stats
#ifdef IOSWINE_SCANOUT_PHASES
                                   , struct phase_ack *phase
#endif
                                   ) {
    ASurfaceControl **controls = NULL;
    size_t count = 0;
    ASurfaceTransactionStats_getASurfaceControls(stats, &controls, &count);
    bool found = false;
    for (size_t i = 0; i < count; i++) if (controls[i] == s.layer) found = true;
    if (controls) ASurfaceTransactionStats_releaseASurfaceControls(controls);
    int64_t latch = ASurfaceTransactionStats_getLatchTime(stats);
#ifdef IOSWINE_SCANOUT_PHASES
    phase->latch = latch;
    if (found) phase->flags |= PHASE_LAYER_STATS;
#endif
    if (!found || (p->frame && latch <= 0)) {
        LOGI("scanout invalid completion generation=%" PRIu64 " frame=%" PRIu64 " found=%d latch_ns=%" PRId64,
             p->generation, p->frame, found, latch);
        return false;
    }

    struct iwsc_reply r = {.h = {.op = IWSC_COMPLETE, .generation = p->generation, .frame = p->frame},
                           .released = p->previous, .latch_ns = latch};
    int fds[2];
    unsigned n = 0;
    if (r.released) {
        errno = 0;
        int release = ASurfaceTransactionStats_getPreviousReleaseFenceFd(stats, s.layer);
        if (release >= 0) {
            r.h.value |= IWSC_RELEASE_FD;
            fds[n++] = release;
        } else if (errno == EMFILE || errno == ENFILE) {
            return false; /* failed fence dup is not an already-released buffer */
        }
    }
    int present = ASurfaceTransactionStats_getPresentFenceFd(stats);
    if (present >= 0) {
        r.h.value |= IWSC_PRESENT_FD;
        fds[n++] = present;
    }
    bool sent = send_reply(s.peer, r, fds, n);
#ifdef IOSWINE_SCANOUT_PHASES
    phase->ack = phase_now();
    if (sent) phase->flags |= PHASE_ACK_SENT;
    if (r.h.value & IWSC_RELEASE_FD) phase->flags |= PHASE_RELEASE_FD;
    if (r.h.value & IWSC_PRESENT_FD) phase->flags |= PHASE_PRESENT_FD;
#endif
    for (unsigned i = 0; i < n; i++) close(fds[i]);
    return sent;
}

static void transaction_complete(void *context, ASurfaceTransactionStats *stats) {
#ifdef IOSWINE_SCANOUT_PHASES
    struct phase_ack phase = {.entry = phase_now(), .flags = PHASE_STALE};
#endif
    struct submission *p = context;
    pthread_mutex_lock(&s.lock);
    if (s.generation && s.generation == p->generation) {
#ifdef IOSWINE_SCANOUT_PHASES
        phase.flags = 0;
        bool sent = send_completion_locked(p, stats, &phase);
#else
        bool sent = send_completion_locked(p, stats);
#endif
        if (sent && p->frame) ++s.completed;
        if (!sent || !p->frame) {
            /* A successful DRAIN has already sent its final release. On error,
             * shutdown alone tells the helper to discard this generation. */
            shutdown(s.peer, SHUT_RDWR);
            s.generation = 0; /* queued bytes cannot submit another frame after a terminal callback */
        }
        if (s.credits == 2 && !p->previous) {
            s.backpressure_latched = sent;
            pthread_cond_broadcast(&s.first_latch);
        }
    }
#ifdef IOSWINE_SCANOUT_PHASES
    phase_complete(p->phase_slot, p->generation, p->frame, &phase);
#endif
    p->generation = 0;
    pthread_mutex_unlock(&s.lock);
}

/* FRAME and DRAIN are submitted on the same reader thread, in order. A
 * concurrent revoke permanently reparents this child to NULL; applying the
 * prepared transaction later cannot reattach it. Never wait for a callback
 * (or invoke an apply with our own callback) while holding the state lock. */
static bool current_locked(int fd, uint64_t generation) {
    return s.peer == fd && s.layer && !s.detached && generation && generation == s.generation;
}

static struct submission *free_submission_locked(void) {
    for (unsigned i = 0; i < s.credits; ++i)
        if (!s.pending[i].generation) return &s.pending[i];
    return NULL;
}

/* The first transaction enables backpressure on a previously unconfigured
 * child. A legal second FRAME can already be on the socket, but must not be
 * applied while SF could still coalesce two buffers under the old policy.
 * Only this startup pair can wait here. The reader retains its second AHB
 * and acquire fence; lifecycle revocation wakes it without granting credit. */
static bool wait_first_latch_locked(int fd, uint64_t generation) {
    struct timespec deadline;
    if (clock_gettime(CLOCK_MONOTONIC, &deadline)) return false;
    ++deadline.tv_sec;
    while (current_locked(fd, generation) && !s.backpressure_latched) {
#ifdef __ANDROID__
        int status = pthread_cond_timedwait_monotonic_np(&s.first_latch, &s.lock, &deadline);
#else
        int status = pthread_cond_clockwait(&s.first_latch, &s.lock, CLOCK_MONOTONIC, &deadline);
#endif
        if (status) return false;
    }
    return current_locked(fd, generation) && s.backpressure_latched;
}

#ifdef IOSWINE_SCANOUT_TIMING
/* Called from the owning Java UI Looper for the current Activity/fixture.
 * No window, display number or mode is accepted from the helper. */
void scanout_display(int scope, int id, int mode, int64_t period, bool vote60) {
    AChoreographer *owner = mode > 0 ? AChoreographer_getInstance() : NULL;
    pthread_mutex_lock(&s.lock);
    timing_display_changed((struct timing_display){scope, id, mode, period}, owner, vote60);
    pthread_mutex_unlock(&s.lock);
}

static void frame_timeline(const AChoreographerFrameCallbackData *data, void *ticket) {
    pthread_mutex_lock(&s.lock);
    timing_vsync((uintptr_t)ticket, data);
    pthread_mutex_unlock(&s.lock);
}
#endif

static int64_t mono_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

static void count_frame_locked(const struct iwsc_frame *f) {
    int64_t now = mono_ns();
    ++s.submitted;
    s.ahb_w = f->width;
    s.ahb_h = f->height;
    s.ahb_stride = f->stride_px;
    s.ahb_format = f->format;
    if (!s.fps_t0 || now - s.fps_last > 1000000000) {
        s.fps_t0 = now;
        s.fps_n = 0;
    }
    s.fps_last = now;
    if (++s.fps_n > 1 && now - s.fps_t0 >= 500000000) {
        s.fps = (double)(s.fps_n - 1) * 1e9 / (double)(now - s.fps_t0);
        s.fps_t0 = now;
        s.fps_n = 1;
    }
}

void scanout_get_stats(struct scanout_stats *out) {
    pthread_mutex_lock(&s.lock);
    *out = (struct scanout_stats){
        .listening = s.listener >= 0 && s.reader_alive, .active = s.layer && !s.detached && s.generation,
        .listener = s.listen_status,
        .generation = s.generation, .credits = s.credits,
        .canvas_w = s.map.client_w, .canvas_h = s.map.client_h,
        .ahb_w = s.ahb_w, .ahb_h = s.ahb_h, .ahb_stride = s.ahb_stride, .ahb_format = s.ahb_format,
        .submitted = s.submitted, .completed = s.completed, .declined = s.declined,
        .last_frame = s.last_frame,
        .fps = s.fps_last && mono_ns() - s.fps_last <= 1000000000 ? s.fps : 0.0,
    };
#ifdef IOSWINE_SCANOUT_TIMING
    struct timing_stats t;
    timing_get_stats(&t);
    out->timing_build = true;
    out->timing_scope = t.display.scope;
    out->timing_display = t.display.id;
    out->timing_mode = t.display.mode;
    out->timing_period_ns = t.display.period_ns;
    out->timing_vote60 = t.vote60;
    out->timing_voted = t.voted;
    out->tagged = t.tagged;
    out->prefetched = t.prefetched;
    out->inflight = t.acquire_inflight;
    out->late = t.late;
    out->timeouts = t.timeout;
    out->unavailable = t.unavailable;
    out->untraced = t.untraced;
    out->wrong_display = t.wrong_display;
#endif
    pthread_mutex_unlock(&s.lock);
}

static void (*_Atomic first_frame_listener)(void);

void scanout_set_first_frame_listener(void (*listener)(void)) { atomic_store(&first_frame_listener, listener); }

static bool submit(int fd, const struct iwsc_frame *f, AHardwareBuffer *buffer, int *fence) {
    pthread_mutex_lock(&s.lock);
    ARect dest;
    struct submission *pending = free_submission_locked();
    bool busy = s.pending[0].generation || s.pending[1].generation;
    bool valid = buffer ? f->h.frame > s.last_frame && destination_locked(f->destination, &dest)
                        : s.last_frame != 0 && !busy;
    if (!current_locked(fd, f->h.generation) || !pending || !valid) {
        pthread_mutex_unlock(&s.lock);
        return false;
    }
    if (buffer && s.credits == 2 && s.last_frame && !s.backpressure_latched &&
        !wait_first_latch_locked(fd, f->h.generation)) {
        pthread_mutex_unlock(&s.lock);
        return false;
    }
#ifdef IOSWINE_SCANOUT_TIMING
    struct timing_token token = {0};
    bool full = buffer && timing_full_scene(f, s.map.client_w, s.map.client_h);
    if (full) timing_next(&s.lock, frame_timeline, *fence, &token);
    /* A pause, resize or session change can occur during the bounded wait. */
    if (!current_locked(fd, f->h.generation)) {
        pthread_mutex_unlock(&s.lock);
        return false;
    }
#endif
    ASurfaceTransaction *t = ASurfaceTransaction_create();
    if (buffer) {
        /* API 31 guarantees each buffered update is presented before release
         * unless the layer is removed. Set on the FIRST buffer transaction:
         * never infer predecessor identity from callbacks for overwritten buffers. */
        if (s.credits == 2 && !s.last_frame) s.set_backpressure(t, s.layer, true);
        ARect crop = {(int32_t)f->crop.left, (int32_t)f->crop.top, (int32_t)f->crop.right, (int32_t)f->crop.bottom};
        ASurfaceTransaction_setGeometry(t, s.layer, &crop, &dest, 0);
        ASurfaceTransaction_setZOrder(t, s.layer, 1);
#ifdef IOSWINE_SCANOUT_TIMING
        if (full) {
            timing_vote(t, s.layer);
            /* Inspect acquire before transferring ownership; arm at most one
             * upcoming VSYNC callback so the next pipelined frame does not stall. */
            if (timing_mark(t, f, token, *fence)) timing_prefetch(frame_timeline);
        }
#endif
        ASurfaceTransaction_setBuffer(t, s.layer, buffer, *fence);
        *fence = -1;
    } else {
        ASurfaceTransaction_reparent(t, s.layer, NULL);
        s.detached = true;
    }
    *pending = (struct submission){.generation = s.generation, .frame = f->h.frame, .previous = s.last_frame};
    if (buffer) count_frame_locked(f);
#ifdef IOSWINE_SCANOUT_PHASES
    unsigned slot = buffer ? s.receiving : 0;
    pending->phase_slot = slot;
    bool overlap = s.pending[0].generation && s.pending[1].generation;
    phase_prepare(slot, t, s.layer, (s.credits == 2 ? PHASE_TWO_CREDITS : 0) | (overlap ? PHASE_OVERLAP : 0));
#endif
    bool first = buffer && !s.last_frame;
    s.last_frame = f->h.frame;
    /* Android 10's implementation requires a non-null context. The slot
     * outlives an Activity and isn't reassigned until this callback runs. */
    ASurfaceTransaction_setOnComplete(t, pending, transaction_complete);
    pthread_mutex_unlock(&s.lock);
#ifdef IOSWINE_SCANOUT_PHASES
    phase_apply(slot);
#endif
    ASurfaceTransaction_apply(t);
#ifdef IOSWINE_SCANOUT_PHASES
    phase_return(slot);
#endif
    ASurfaceTransaction_delete(t);
    if (first) {
        /* The viewer drops its waiting card now, not on its next status poll. */
        void (*listener)(void) = atomic_load(&first_frame_listener);
        if (listener) listener();
    }
    return true;
}

static void serve(int fd) {
    union packet p;
    int fence = -1;
    if (!readable(fd, 2000) || receive(fd, &p, sizeof(p), false, &fence) != sizeof(p.hello) ||
        !negotiate(fd, &p.hello)) goto end;
    struct iwsc_hello offer = p.hello;
    for (;;) {
        ssize_t n = receive(fd, &p, sizeof(p), false, &fence);
        if (n < 0) break;
        if (p.h.op == IWSC_DRAIN && n == sizeof(p.h) && !p.h.value && !p.h.frame && !p.h.fd_count) {
            if (!submit(fd, &p.frame, NULL, &fence)) break;
            /* OnComplete sends the final release before shutting down this socket. */
            continue;
        }
        if (p.h.op != IWSC_FRAME || n != sizeof(p.frame) || !valid_frame(&p.frame, &offer, fence)) break;
#ifdef IOSWINE_SCANOUT_PHASES
        s.receiving = phase_accept(p.h.generation, p.h.frame, fence >= 0);
#endif
        AHardwareBuffer *buffer = receive_buffer(fd);
        if (!buffer) {
#ifdef IOSWINE_SCANOUT_PHASES
            phase_reject(s.receiving);
#endif
            break;
        }
#ifdef IOSWINE_SCANOUT_PHASES
        phase_handle(s.receiving);
#endif
        bool accepted = matches_buffer(&p.frame, buffer) && submit(fd, &p.frame, buffer, &fence);
        AHardwareBuffer_release(buffer); /* framework retains its submitted reference */
        if (!accepted) {
#ifdef IOSWINE_SCANOUT_PHASES
            phase_reject(s.receiving);
#endif
            break;
        }
    }
end:
    if (fence >= 0) close(fence);
    pthread_mutex_lock(&s.lock);
    if (s.peer == fd) {
        if (!s.detached) {
            /* Send while this lock still pins the peer and generation. If the
             * packet cannot be delivered, revoke_locked supplies EOF instead. */
            send_reply(fd, (struct iwsc_reply){.h = {.op = IWSC_DECLINED, .generation = s.generation}}, NULL, 0);
            ++s.declined;
        }
        revoke_locked();
    }
    pthread_mutex_unlock(&s.lock);
}

static bool transient_accept_error(int err) {
#if EWOULDBLOCK != EAGAIN
    if (err == EWOULDBLOCK) return true;
#endif
    return err == EINTR || err == EAGAIN || err == ECONNABORTED ||
           err == EMFILE || err == ENFILE;
}

static void *reader(void *arg) {
    int listener = (int)(intptr_t)arg;
    unsigned backoff_ms = 1;
    for (;;) {
        int fd = accept4(listener, NULL, NULL, SOCK_CLOEXEC);
        if (fd < 0) {
            int err = errno;
            pthread_mutex_lock(&s.lock);
            bool active = s.listener == listener;
            if (active && !transient_accept_error(err)) {
                s.listen_status.stage = "accept";
                s.listen_status.error = err;
                s.reader_alive = false;
                revoke_locked();
                shutdown(listener, SHUT_RDWR);
                pthread_mutex_unlock(&s.lock);
                LOGI("scanout accept failed: errno=%d (%s)", err, strerror(err));
                return NULL;
            }
            pthread_mutex_unlock(&s.lock);
            if (!active) break;
            if (err != EINTR) {
                struct timespec ts = {0, (long)backoff_ms * 1000000L};
                nanosleep(&ts, NULL);
                if (backoff_ms < 32) backoff_ms *= 2;
            }
            continue;
        }
        backoff_ms = 1;
        struct ucred cred;
        socklen_t size = sizeof(cred);
        bool trusted = getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &size) == 0 && size == sizeof(cred) &&
                       cred.pid > 0 && trusted_uid(cred.uid);
        pthread_mutex_lock(&s.lock);
        bool active = s.listener == listener;
        if (trusted && active) s.peer = fd;
        pthread_mutex_unlock(&s.lock);
        if (trusted && active) serve(fd);
        close(fd);
        if (!active) break;
    }
    pthread_mutex_lock(&s.lock);
    if (s.listener == listener) s.reader_alive = false;
    pthread_mutex_unlock(&s.lock);
    return NULL;
}

bool scanout_start(void) {
    pthread_mutex_lock(&s.lock);
    if (s.listener >= 0 && s.reader_alive) {
        pthread_mutex_unlock(&s.lock);
        return true;
    }
    if (s.listener >= 0) {
        int dead_fd = s.listener;
        pthread_t dead_reader = s.reader;
        s.listener = -1;
        revoke_locked();
        pthread_mutex_unlock(&s.lock);
        pthread_join(dead_reader, NULL);
        close(dead_fd);
#ifdef IOSWINE_SCANOUT_PHASES
        phase_close();
#endif
        pthread_mutex_lock(&s.lock);
        if (s.listener >= 0 && s.reader_alive) {
            pthread_mutex_unlock(&s.lock);
            return true;
        }
    }
    int fd = start_abstract_listener(IWSC_SOCKET, SOCK_SEQPACKET, 1, &s.reader, reader, &s.listen_status);
    int error = s.listen_status.error;
    if (fd < 0) {
        LOGI("@%s %s failed: errno=%d (%s)", IWSC_SOCKET, s.listen_status.stage, error, strerror(error));
    } else {
        s.listener = fd;
        s.reader_alive = true;
#ifdef IOSWINE_SCANOUT_TWO_CREDITS
        s.set_backpressure = (set_backpressure_fn)dlsym(RTLD_DEFAULT, "ASurfaceTransaction_setEnableBackPressure");
#endif
#ifdef IOSWINE_SCANOUT_PHASES
        phase_open();
#endif
        LOGI("scanout listening @%s", IWSC_SOCKET);
    }
    pthread_mutex_unlock(&s.lock);
    if (fd < 0) errno = error;
    return fd >= 0;
}

void scanout_stop(void) {
    scanout_target(NULL, 0, NULL);
    pthread_mutex_lock(&s.lock);
#ifdef IOSWINE_SCANOUT_TIMING
    timing_display_changed((struct timing_display){0}, NULL, false);
#endif
    int listener = s.listener;
    pthread_t reader_thread = s.reader;
    s.listener = -1;
    s.reader_alive = false;
    s.listen_status = (struct listener_status){0};
    if (listener >= 0) {
        shutdown(listener, SHUT_RDWR);
        revoke_locked(); /* includes a peer still waiting for HELLO */
    }
    pthread_mutex_unlock(&s.lock);
    if (listener >= 0) {
        pthread_join(reader_thread, NULL);
        close(listener);
#ifdef IOSWINE_SCANOUT_PHASES
        phase_close(); /* writer has joined; dump outside the measured workload */
#endif
    }
}
