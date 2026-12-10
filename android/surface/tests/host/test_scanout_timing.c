/* Real scanout reader, condition wait, mock SurfaceControl and protocol from
 * the lifecycle suite. The test controls callback delivery, not wall-clock
 * sleeps or made-up presentation timestamps. */
#define main scanout_lifecycle_suite
#include "test_scanout.c"
#undef main
#define ioctl test_fence_info
#include "scanout_timing.c"
#undef ioctl

struct AChoreographerFrameCallbackData { size_t preferred; int64_t id, deadline; };
static pthread_mutex_t posted_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t posted_cond = PTHREAD_COND_INITIALIZER;
static AChoreographer_vsyncCallback posted;
static void *cookie;
static bool tracing = true;
static int tokens, votes;
static char marker[128];

bool ATrace_isEnabled(void) { return tracing; }
void ATrace_endSection(void) {}
void ATrace_beginSection(const char *name) { assert(strlen(name) < sizeof(marker)); strcpy(marker, name); }

void AChoreographer_postVsyncCallback(AChoreographer *owner, AChoreographer_vsyncCallback cb, void *arg) {
    assert(owner == AChoreographer_getInstance());
    pthread_mutex_lock(&posted_lock);
    assert(!posted);
    posted = cb; cookie = arg;
    pthread_cond_signal(&posted_cond);
    pthread_mutex_unlock(&posted_lock);
}
size_t AChoreographerFrameCallbackData_getFrameTimelinesLength(const AChoreographerFrameCallbackData *d) { (void)d; return 2; }
size_t AChoreographerFrameCallbackData_getPreferredFrameTimelineIndex(const AChoreographerFrameCallbackData *d) { return d->preferred; }
AVsyncId AChoreographerFrameCallbackData_getFrameTimelineVsyncId(const AChoreographerFrameCallbackData *d, size_t i) {
    assert(i == 1); return d->id;
}
int64_t AChoreographerFrameCallbackData_getFrameTimelineDeadlineNanos(const AChoreographerFrameCallbackData *d, size_t i) {
    assert(i == 1); return d->deadline;
}
void ASurfaceTransaction_setFrameTimeline(ASurfaceTransaction *t, AVsyncId id) {
    assert(t->layer && !t->detach && id > 0); ++tokens;
}
void ASurfaceTransaction_setFrameRateWithChangeStrategy(ASurfaceTransaction *t, ASurfaceControl *layer,
                                                        float hz, int8_t compatibility, int8_t strategy) {
    assert(t->layer == layer && hz == 60 && compatibility == 0 && strategy == 0); ++votes;
}

static bool has_posted(void) {
    pthread_mutex_lock(&posted_lock);
    bool yes = posted != NULL;
    pthread_mutex_unlock(&posted_lock);
    return yes;
}

static void wait_post(void) {
    pthread_mutex_lock(&posted_lock);
    while (!posted) pthread_cond_wait(&posted_cond, &posted_lock);
    pthread_mutex_unlock(&posted_lock);
}

static void wait_waiting(void) {
    for (;;) {
        pthread_mutex_lock(&s.lock);
        bool waiting = timing.waiting != 0;
        pthread_mutex_unlock(&s.lock);
        if (waiting) return;
        struct timespec brief = {0, 200000};
        nanosleep(&brief, NULL);
    }
}

static int64_t deliver_abs(int64_t id, int64_t deadline) {
    wait_post();
    pthread_mutex_lock(&posted_lock);
    AChoreographer_vsyncCallback cb = posted;
    void *arg = cookie;
    posted = NULL;
    pthread_mutex_unlock(&posted_lock);
    AChoreographerFrameCallbackData d = {.preferred = 1, .id = id, .deadline = deadline};
    cb(&d, arg);
    return deadline;
}

static int64_t deliver_ns(int64_t id, int64_t delta_ns) {
    return deliver_abs(id, monotonic_ns() + delta_ns);
}

static void deliver(int64_t id, bool timely) {
    deliver_ns(id, timely ? 100000000 : -1);
}

static void retire_if_posted(int64_t id) {
    if (has_posted()) deliver(id, true);
}

static struct iwsc_frame full_frame(uint64_t gen, unsigned n) {
    struct iwsc_frame f = frame(gen, n);
    f.crop = (struct iwsc_rect){0, 0, 64, 64};
    f.destination = (struct iwsc_rect){0, 0, 200, 400};
    return f;
}

static void send_full(int fd, uint64_t gen, unsigned n) {
    send_frame(fd, full_frame(gen, n), -1, desc);
}

static void finish_frame(int fd, unsigned n) {
    complete(next_tx(), true, -1, -1);
    assert(reply(fd, IWSC_COMPLETE, NULL).h.frame == n);
}

int main(void) {
    assert(scanout_lifecycle_suite() == 0);
    int initial = fd_count();
    alarm(15);
    ANativeWindow *w = test_window_create(400, 800);
    isws_info_t map;
    assert(!isws_compute_mapping(400, 800, 200, 400, 0, &map));
    assert(scanout_start());
    scanout_target(w, getpid(), &map);
    scanout_display(TIMING_PHYSICAL, 0, 2, 16666667, true);
    int fd = open_helper();
    uint64_t gen = reply(fd, IWSC_READY, NULL).h.generation;
    send_full(fd, gen, 1); deliver(101, true); finish_frame(fd, 1);
    char expected[128];
    snprintf(expected, sizeof(expected), "IWBUF/%016" PRIx64 "/1/101/0/64/64/80/16666667", gen);
    assert(!strcmp(marker, expected) && tokens == 1 && votes == 1 && has_posted());
    /* Duplicate waited VSYNC ID is rejected without arming another callback. */
    send_full(fd, gen, 2); wait_waiting(); deliver(101, true); finish_frame(fd, 2);
    assert(!has_posted() && timing.invalid == 1 && tokens == 1);
    /* Expired waited deadline is rejected by timing_mark. */
    send_full(fd, gen, 3); wait_waiting(); deliver(103, false); finish_frame(fd, 3);
    assert(!has_posted() && timing.late == 1 && tokens == 1);
    /* Stalled callback times out and late retirement must not populate ready or retag frame 5. */
    send_full(fd, gen, 4); wait_post(); finish_frame(fd, 4);
    assert(timing.timeout == 1);
    deliver(104, true);
    pthread_mutex_lock(&s.lock);
    assert(timing.ready.id == 0 && timing.outstanding == 0);
    pthread_mutex_unlock(&s.lock);
    send_full(fd, gen, 5); wait_waiting(); deliver(105, true); finish_frame(fd, 5);
    assert(tokens == 2 && has_posted());
    /* Mode switch while actively waiting invalidates this generation permanently. */
    send_full(fd, gen, 6); wait_waiting();
    scanout_display(TIMING_PHYSICAL, 0, 3, 8333333, true);
    deliver(106, true); finish_frame(fd, 6);
    scanout_display(TIMING_PHYSICAL, 0, 2, 16666667, true);
    send_full(fd, gen, 7); finish_frame(fd, 7); /* same generation cannot resume tagging */
    assert(tokens == 2 && votes == 1 && timing.invalid == 1 && timing.late == 1 && timing.timeout == 1);
    assert(timing.changed && timing.mode_change == 2 && timing.tagged == 2);
    close(fd);
    retire_if_posted(107);

    /* Wrong physical display, private virtual scope, untraced, missing API, and acquire fence cases. */
    scanout_display(TIMING_PHYSICAL, 30, 1, 16666667, false);
    fd = open_helper(); gen = reply(fd, IWSC_READY, NULL).h.generation;
    send_full(fd, gen, 1); finish_frame(fd, 1);
    assert(timing.wrong_display == 1 && tokens == 2 && !has_posted());
    scanout_display(TIMING_PRIVATE, 30, 1, 16666667, true);
    tracing = false;
    send_full(fd, gen, 2); finish_frame(fd, 2);
    assert(timing.untraced == 1 && !has_posted());
    tracing = true;
    send_full(fd, gen, 3); deliver(110, true); finish_frame(fd, 3);
    assert(tokens == 3 && votes == 1 && strstr(marker, "/110/30/") && has_posted());
    /* Android 29-style symbol table clears any prefetched token and skips tagging. */
    deliver(111, true); /* populates timing.ready while tracing is active */
    __typeof__(api.post) post = api.post;
    api.post = NULL;
    send_full(fd, gen, 4); finish_frame(fd, 4);
    assert(timing.unavailable == 1 && tokens == 3 && !has_posted());
    api.post = post;

    /* Acquire fence semantics:
     * 1) Healthy in-flight fence (status == 0) IS tagged and counted in acquire_inflight.
     * 2) Already-signaled fence (status == 1) IS tagged without bumping acquire_inflight.
     * 3) Error fence (status < 0 by timing_mark) is REJECTED (acquire_error).
     * 4) Non-sync_file / bad fd (ioctl failure) is REJECTED (acquire_error). */
    int fences[2], bad_pipe[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fences) == 0 && pipe(bad_pipe) == 0);
    atomic_store(&test_fence_status, 0);
    send_frame(fd, full_frame(gen, 5), fences[0], desc); deliver(112, true); finish_frame(fd, 5);
    assert(tokens == 4 && timing.tagged == 2 && timing.acquire_inflight == 1 && timing.acquire_error == 0);
    assert(strstr(marker, "/5/112/30/") && has_posted());
    /* Deliver next VSYNC BEFORE frame 6 arrives -> non-blocking prefetch with signaled fence (status == 1). */
    deliver(113, true);
    atomic_store(&test_fence_status, 1);
    send_frame(fd, full_frame(gen, 6), fences[0], desc); finish_frame(fd, 6);
    assert(tokens == 5 && timing.tagged == 3 && timing.prefetched == 1);
    assert(timing.acquire_inflight == 1 && timing.acquire_error == 0 && strstr(marker, "/6/113/30/"));
    /* Fence transitions from healthy (0) at valid_frame() to error (-1) at timing_mark() -> REJECTED! */
    atomic_store(&test_fence_status, 0);
    atomic_store(&test_fence_next_status, -1);
    atomic_store(&test_fence_flip, true);
    deliver(114, true);
    send_frame(fd, full_frame(gen, 7), fences[0], desc); finish_frame(fd, 7);
    assert(tokens == 5 && timing.tagged == 3 && timing.acquire_error == 1 && timing.acquire_inflight == 1);
    assert(!has_posted()); /* rejected frame does not arm another prefetch */
    atomic_store(&test_fence_status, 0);
    /* Direct timing_mark check for ioctl failure (bad/non-sync_file fd) -> REJECTED! */
    ASurfaceTransaction *dummy_tx = ASurfaceTransaction_create();
    ASurfaceControl dummy_layer = {.name = "ioswine-metal-dummy"};
    dummy_tx->layer = &dummy_layer;
    struct iwsc_frame dummy_f = full_frame(gen, 8);
    pthread_mutex_lock(&s.lock);
    assert(!timing_mark(dummy_tx, &dummy_f, (struct timing_token){115, monotonic_ns() + 100000000}, bad_pipe[0]));
    assert(tokens == 5 && timing.acquire_error == 2);
    pthread_mutex_unlock(&s.lock);
    ASurfaceTransaction_delete(dummy_tx);
    close(bad_pipe[0]); close(bad_pipe[1]);

    /* Pause/revocation invalidates both a ready prefetched token and an armed callback across generations. */
    send_full(fd, gen, 8); wait_waiting(); deliver(116, true); finish_frame(fd, 8);
    assert(tokens == 6 && has_posted());
    deliver(117, true); /* ready token sitting in timing.ready */
    pthread_mutex_lock(&s.lock); assert(timing.ready.id == 117); pthread_mutex_unlock(&s.lock);
    scanout_target(NULL, 0, NULL);
    char ch; assert(read(fd, &ch, 1) == 0); close(fd);
    pthread_mutex_lock(&s.lock); assert(timing.ready.id == 0 && timing.armed == 0); pthread_mutex_unlock(&s.lock);

    scanout_target(w, getpid(), &map);
    fd = open_helper(); gen = reply(fd, IWSC_READY, NULL).h.generation;
    send_full(fd, gen, 1); wait_post();
    scanout_target(NULL, 0, NULL);
    assert(read(fd, &ch, 1) == 0); close(fd);
    deliver(118, true); /* old callback retires harmlessly, never populates ready or tags successor */
    pthread_mutex_lock(&s.lock); assert(timing.ready.id == 0 && timing.outstanding == 0); pthread_mutex_unlock(&s.lock);
    assert(tokens == 6);

#ifdef IOSWINE_SCANOUT_TWO_CREDITS
    /* Two-credit pipelining with non-blocking prefetch, in-flight acquire fence,
     * duplicate/expired token rejection, and mode-change invalidation. */
    scanout_target(w, getpid(), &map);
    scanout_display(TIMING_PHYSICAL, 0, 2, 16666667, false);
    hello.h.value = IWSC_AHB | IWSC_TWO_CREDITS;
    fd = open_helper(); struct iwsc_reply ready = reply(fd, IWSC_READY, NULL);
    assert(ready.h.value == hello.h.value); gen = ready.h.generation;

    /* Frame 1: sets backpressure, tags 121, and arms prefetch before first latch. */
    send_full(fd, gen, 1); wait_waiting(); deliver(121, true);
    ASurfaceTransaction first = next_tx();
    assert(first.backpressure && strstr(marker, "/1/121/0/") && has_posted());
    /* Frame 2 arrives before Frame 1 latches; prefetch 122 fires while Frame 1 is still unlatched. */
    send_full(fd, gen, 2);
    deliver(122, true);
    complete(first, true, -1, -1);
    assert(reply(fd, IWSC_COMPLETE, NULL).h.frame == 1);
    /* Frame 2 immediately consumes prefetched 122 without another deliver() call! */
    ASurfaceTransaction a = next_tx();
    assert(!a.backpressure && strstr(marker, "/2/122/0/") && timing.prefetched == 1 && has_posted());

    /* True 2-credit overlap: while Frame 2 (a) is STILL in flight, prefetch 123 fires and
     * Frame 3 arrives with a healthy in-flight acquire fence (status == 0) -> non-blocking tag! */
    deliver(123, true);
    atomic_store(&test_fence_status, 0);
    send_frame(fd, full_frame(gen, 3), fences[0], desc);
    ASurfaceTransaction b = next_tx();
    assert(strstr(marker, "/3/123/0/") && a.context != b.context && timing.prefetched == 2);
    assert(timing.acquire_inflight == 1 && timing.acquire_error == 0 && has_posted());
    /* Reverse completion order preserves release identity. */
    complete(b, true, -1, -1); assert(reply(fd, IWSC_COMPLETE, NULL).released == 2);
    complete(a, true, -1, -1); assert(reply(fd, IWSC_COMPLETE, NULL).released == 1);

    /* Duplicate prefetched VSYNC ID (123 again) is rejected and NEVER reused -> falls back to wait. */
    deliver(123, true);
    pthread_mutex_lock(&s.lock); assert(timing.ready.id == 0 && timing.invalid == 1); pthread_mutex_unlock(&s.lock);
    send_full(fd, gen, 4); wait_waiting(); deliver(124, true);
    a = next_tx();
    assert(strstr(marker, "/4/124/0/") && has_posted());

    /* Prefetched token with already-expired deadline is dropped on arrival -> falls back to wait. */
    deliver(125, false);
    pthread_mutex_lock(&s.lock); assert(timing.ready.id == 0); pthread_mutex_unlock(&s.lock);
    send_full(fd, gen, 5); wait_waiting(); deliver(126, true);
    b = next_tx();
    assert(strstr(marker, "/5/126/0/") && a.context != b.context && has_posted());
    complete(a, true, -1, -1); assert(reply(fd, IWSC_COMPLETE, NULL).released == 3);

    /* Prefetched token that expires while sitting in timing.ready (1 ms TTL) is discarded -> fresh wait. */
    int64_t expire_ns = deliver_ns(127, 1000000);
    while (monotonic_ns() <= expire_ns) {
        struct timespec brief = {0, 200000};
        nanosleep(&brief, NULL);
    }
    send_full(fd, gen, 6); wait_waiting(); deliver(128, true);
    a = next_tx();
    assert(strstr(marker, "/6/128/0/") && a.context != b.context && has_posted());
    complete(b, true, -1, -1); assert(reply(fd, IWSC_COMPLETE, NULL).released == 4);

    /* Dying prefetched token (<2 ms remaining) is discarded in timing_next so it
     * cannot expire before timing_mark() and leave an untagged submission. */
    unsigned late_before = timing.late, pref_before = timing.prefetched;
    deliver_ns(129, 500000);
    send_full(fd, gen, 7); wait_waiting(); deliver(130, true);
    b = next_tx();
    assert(strstr(marker, "/7/130/0/") && a.context != b.context && has_posted());
    assert(timing.late == late_before && timing.prefetched == pref_before);
    complete(a, true, -1, -1); assert(reply(fd, IWSC_COMPLETE, NULL).released == 5);

    /* Mode change invalidates a live prefetched token while another frame is still in flight. */
    deliver(131, true);
    pthread_mutex_lock(&s.lock); assert(timing.ready.id == 131); pthread_mutex_unlock(&s.lock);
    scanout_display(TIMING_PHYSICAL, 0, 3, 8333333, false);
    pthread_mutex_lock(&s.lock); assert(timing.ready.id == 0 && timing.changed); pthread_mutex_unlock(&s.lock);
    send_full(fd, gen, 8);
    a = next_tx();
    assert(timing.mode_change == 1 && tokens == 13); /* Frame 8 went through untagged */
    complete(b, true, -1, -1); assert(reply(fd, IWSC_COMPLETE, NULL).released == 6);
    complete(a, true, -1, -1); assert(reply(fd, IWSC_COMPLETE, NULL).released == 7);
    assert(backpressure_calls == 1 && timing.tagged == 7);
    close(fd);
    retire_if_posted(132);

    /* Private 60 Hz virtual display driven by a 120 Hz (~8.243 ms) Choreographer:
     * skip intermediate half-period ticks for both prefetched and waited frames,
     * and discard private prefetches with <=5.5 ms remaining before deadline. */
    scanout_display(TIMING_PRIVATE, 88, 93, 16666667, false);
    fd = open_helper(); ready = reply(fd, IWSC_READY, NULL);
    assert(ready.h.value == hello.h.value); gen = ready.h.generation;
    const int64_t step120 = 8243000;
    int64_t d0 = monotonic_ns() + 13667000;
    send_full(fd, gen, 1); wait_waiting(); deliver_abs(200, d0);
    first = next_tx();
    assert(strstr(marker, "/1/200/88/") && has_posted());
    complete(first, true, -1, -1); assert(reply(fd, IWSC_COMPLETE, NULL).h.frame == 1);
    /* Half-period prefetch 201 (d0 + 8.243 ms) is skipped and automatically re-arms! */
    deliver_abs(201, d0 + step120);
    pthread_mutex_lock(&s.lock);
    assert(timing.ready.id == 0 && timing.last_id == 201 && timing.armed != 0);
    pthread_mutex_unlock(&s.lock);
    assert(has_posted());
    /* Full-period prefetch 202 (d0 + 16.486 ms) is stored in timing.ready and consumed by frame 2. */
    deliver_abs(202, d0 + 2 * step120);
    pthread_mutex_lock(&s.lock);
    assert(timing.ready.id == 202);
    pthread_mutex_unlock(&s.lock);
    send_full(fd, gen, 2);
    a = next_tx();
    assert(strstr(marker, "/2/202/88/") && timing.prefetched == 1 && has_posted());
    /* Frame 3 arrives early and joins the armed callback; half-period 203 is skipped while
     * waiting, re-arms, and full-period 204 wakes frame 3 on the 60 Hz beat. */
    send_full(fd, gen, 3); wait_waiting();
    deliver_abs(203, d0 + 3 * step120);
    wait_waiting();
    assert(has_posted());
    deliver_abs(204, d0 + 4 * step120);
    b = next_tx();
    assert(strstr(marker, "/3/204/88/") && a.context != b.context && has_posted());
    complete(a, true, -1, -1); assert(reply(fd, IWSC_COMPLETE, NULL).released == 1);
    /* Private prefetched token with <=5.5 ms left (4 ms) is discarded for fence-less
     * or in-flight GPU frames, but accepted when the acquire fence is already signaled. */
    unsigned priv_pref_before = timing.prefetched;
    deliver_ns(205, 4000000);
    send_full(fd, gen, 4); wait_waiting();
    deliver_abs(206, monotonic_ns() + 20000000);
    a = next_tx();
    assert(strstr(marker, "/4/206/88/") && timing.prefetched == priv_pref_before && has_posted());
    complete(b, true, -1, -1); assert(reply(fd, IWSC_COMPLETE, NULL).released == 2);
    /* In-flight fence (status == 0) with 4 ms left is also discarded to avoid App Deadline Missed. */
    atomic_store(&test_fence_status, 0);
    deliver_ns(207, 4000000);
    send_frame(fd, full_frame(gen, 5), fences[0], desc); wait_waiting();
    int64_t d5 = monotonic_ns() + 20000000;
    deliver_abs(208, d5);
    b = next_tx();
    assert(strstr(marker, "/5/208/88/") && timing.prefetched == priv_pref_before && has_posted());
    complete(a, true, -1, -1); assert(reply(fd, IWSC_COMPLETE, NULL).released == 3);
    /* Already-signaled fence (status == 1) with 4 ms left IS accepted as a prefetch hit! */
    atomic_store(&test_fence_status, 1);
    deliver_ns(209, 4000000);
    send_frame(fd, full_frame(gen, 6), fences[0], desc);
    a = next_tx();
    assert(strstr(marker, "/6/209/88/") && timing.prefetched == priv_pref_before + 1 && has_posted());
    /* Failed timing_mark (acquire_error) must not poison timing.last_deadline. */
    pthread_mutex_lock(&s.lock);
    int64_t prev_deadline = timing.last_deadline;
    pthread_mutex_unlock(&s.lock);
    atomic_store(&test_fence_status, 0);
    atomic_store(&test_fence_next_status, -1);
    atomic_store(&test_fence_flip, true);
    deliver_abs(210, prev_deadline + 2 * step120);
    send_frame(fd, full_frame(gen, 7), fences[0], desc);
    complete(b, true, -1, -1); assert(reply(fd, IWSC_COMPLETE, NULL).released == 4);
    b = next_tx();
    pthread_mutex_lock(&s.lock);
    assert(timing.last_deadline == prev_deadline);
    pthread_mutex_unlock(&s.lock);
    atomic_store(&test_fence_status, 0);
    complete(a, true, -1, -1); assert(reply(fd, IWSC_COMPLETE, NULL).released == 5);
    complete(b, true, -1, -1); assert(reply(fd, IWSC_COMPLETE, NULL).released == 6);
    close(fd);
    retire_if_posted(211);
#endif

    close(fences[0]); close(fences[1]);
    scanout_stop();
    test_window_destroy(w);
    assert(fd_count() == initial && !layers && imports == releases);
    puts("FrameTimeline receiver: preferred token/owner, prefetch, acquire fence, deadline, timeout, mode switch, virtual scope and 2-credit invalidation passed");
}
