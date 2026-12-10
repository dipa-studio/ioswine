/* Host lifecycle/ownership tests, not a compositor or GPU benchmark. Uses the
 * real protocol and seqpacket/SCM_RIGHTS. Only the NDK objects and sync_file
 * inspection are substituted. Delays OnComplete across Activity recreation. */
#define _GNU_SOURCE
#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/sync_file.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <unistd.h>
#include "android/surface_control.h"

static _Atomic int test_fence_status = 0;
static _Atomic int test_fence_next_status = 0;
static _Atomic bool test_fence_flip = false;
static int test_fence_info(int fd, unsigned long request, struct sync_file_info *info) {
    assert(request == SYNC_IOC_FILE_INFO);
    int kind;
    socklen_t n = sizeof(kind);
    if (getsockopt(fd, SOL_SOCKET, SO_TYPE, &kind, &n) != 0) return -1; /* test sync_file = socket */
    if (atomic_exchange(&test_fence_flip, false)) {
        info->status = atomic_load(&test_fence_status);
        atomic_store(&test_fence_status, atomic_load(&test_fence_next_status));
    } else {
        info->status = atomic_load(&test_fence_status);
    }
    return 0;
}
static _Atomic int test_accept_err_idx = -1;
static int test_accept_errs[8];
static int test_accept_err_count;
static _Atomic int test_accept_injected;
static int test_accept4_hook(int fd, struct sockaddr *addr, socklen_t *len, int flags) {
    int idx = atomic_load(&test_accept_err_idx);
    if (idx >= 0 && idx < test_accept_err_count) {
        if (idx + 1 < test_accept_err_count)
            atomic_store(&test_accept_err_idx, idx + 1);
        else
            atomic_store(&test_accept_err_idx, -1);
        atomic_fetch_add(&test_accept_injected, 1);
        errno = test_accept_errs[idx];
        return -1;
    }
    return accept4(fd, addr, len, flags);
}
#define ioctl test_fence_info
#define accept4 test_accept4_hook
#include "scanout.c"
#undef accept4
#undef ioctl
#undef LOGI

#undef ISWS_SOCKET_NAME
#define ISWS_SOCKET_NAME IWSC_SOCKET "-presenter" /* same per-test isolation as IWC1 */
#include "server.c" /* drive the actual Activity/v1 lifecycle entry points */

struct AHardwareBuffer {
    AHardwareBuffer_Desc d;
    int fd;
};
struct ASurfaceControl {
    char name[48];
};
struct ASurfaceTransaction {
    ASurfaceControl *layer;
    bool backpressure;
    ARect crop, dst;
    ASurfaceTransaction_OnComplete complete;
#ifdef IOSWINE_SCANOUT_PHASES
    ASurfaceTransaction_OnCommit commit;
    void *commit_context;
#endif
    void *context;
    int acquire;
    bool detach;
};
struct ASurfaceTransactionStats {
    ASurfaceControl *layer;
    int release, present;
};
enum { TEST_FENCE_DUP_FAILED = -2 };
static pthread_mutex_t mock_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t applied = PTHREAD_COND_INITIALIZER;
static struct ASurfaceTransaction tx;
static int imports, releases, layers, detaches;
static const AHardwareBuffer_Desc desc = {
    .width = 64, .height = 64, .stride = 80, .format = 1, .usage = SCAN_USAGE, .layers = 1};

#ifdef IOSWINE_SCANOUT_TWO_CREDITS
static unsigned backpressure_calls;
void ASurfaceTransaction_setEnableBackPressure(ASurfaceTransaction *t, ASurfaceControl *layer, bool enable) {
    assert(t && layer && enable);
    t->backpressure = true;
    ++backpressure_calls;
}
#endif

int AHardwareBuffer_isSupported(const AHardwareBuffer_Desc *d) {
    return d->width == 64;
}
int AHardwareBuffer_recvHandleFromUnixSocket(int fd, AHardwareBuffer **out) {
    AHardwareBuffer *b = calloc(1, sizeof(*b));
    assert(b);
    struct iovec iov = {&b->d, sizeof(b->d)};
    union {
        struct cmsghdr align;
        char data[CMSG_SPACE(sizeof(int))];
    } ctrl;
    struct msghdr m = {
        .msg_iov = &iov, .msg_iovlen = 1, .msg_control = ctrl.data, .msg_controllen = sizeof(ctrl.data)};
    assert(recvmsg(fd, &m, MSG_CMSG_CLOEXEC) == sizeof(b->d));
    struct cmsghdr *c = CMSG_FIRSTHDR(&m);
    assert(c && c->cmsg_len == CMSG_LEN(sizeof(int)) && c->cmsg_type == SCM_RIGHTS);
    memcpy(&b->fd, CMSG_DATA(c), sizeof(int));
    *out = b;
    imports++;
    return 0;
}
void AHardwareBuffer_describe(const AHardwareBuffer *b, AHardwareBuffer_Desc *d) {
    *d = b->d;
}
void AHardwareBuffer_release(AHardwareBuffer *b) {
    close(b->fd);
    free(b);
    releases++;
}
ASurfaceControl *ASurfaceControl_createFromWindow(ANativeWindow *w, const char *name) {
    assert(w && !strncmp(name, "ioswine-metal-", 14));
    ASurfaceControl *layer = calloc(1, sizeof(*layer));
    assert(layer && strlen(name) < sizeof(layer->name));
    strcpy(layer->name, name);
    layers++;
    return layer;
}
void ASurfaceControl_release(ASurfaceControl *layer) {
    free(layer);
    layers--;
}
ASurfaceTransaction *ASurfaceTransaction_create(void) {
    ASurfaceTransaction *t = calloc(1, sizeof(*t));
    assert(t);
    t->acquire = -1;
    return t;
}
void ASurfaceTransaction_delete(ASurfaceTransaction *t) {
    free(t);
}
void ASurfaceTransaction_setGeometry(ASurfaceTransaction *t, ASurfaceControl *l, const ARect *c,
                                     const ARect *d, int x) {
    assert(x == 0);
    t->layer = l;
    t->crop = *c;
    t->dst = *d;
}
void ASurfaceTransaction_setZOrder(ASurfaceTransaction *t, ASurfaceControl *l, int32_t z) {
    assert(l == t->layer && z > 0);
}
void ASurfaceTransaction_setBuffer(ASurfaceTransaction *t, ASurfaceControl *l, AHardwareBuffer *b, int fd) {
    assert(l == t->layer && b);
    t->acquire = fd;
}
void ASurfaceTransaction_reparent(ASurfaceTransaction *t, ASurfaceControl *l, ASurfaceControl *parent) {
    assert(!parent);
    t->layer = l;
    t->detach = true;
}
void ASurfaceTransaction_setOnComplete(ASurfaceTransaction *t, void *ctx, ASurfaceTransaction_OnComplete cb) {
    assert(ctx && cb);
    t->context = ctx;
    t->complete = cb;
}
void ASurfaceTransaction_apply(ASurfaceTransaction *t) {
    pthread_mutex_lock(&mock_lock);
    if (t->detach)
        detaches++;
    if (t->complete) {
        assert(!tx.complete);
        tx = *t;
        pthread_cond_signal(&applied);
    }
    pthread_mutex_unlock(&mock_lock);
}
void ASurfaceTransactionStats_getASurfaceControls(ASurfaceTransactionStats *st, ASurfaceControl ***out,
                                                  size_t *n) {
    *out = &st->layer;
    *n = st->layer ? 1 : 0;
}
void ASurfaceTransactionStats_releaseASurfaceControls(ASurfaceControl **controls) {
    (void)controls;
}
int64_t ASurfaceTransactionStats_getLatchTime(ASurfaceTransactionStats *st) {
    (void)st;
    return 123456;
}
int ASurfaceTransactionStats_getPreviousReleaseFenceFd(ASurfaceTransactionStats *st, ASurfaceControl *l) {
    assert(st->layer == l);
    if (st->release == TEST_FENCE_DUP_FAILED) {
        errno = EMFILE;
        return -1;
    }
    return st->release >= 0 ? dup(st->release) : -1;
}
int ASurfaceTransactionStats_getPresentFenceFd(ASurfaceTransactionStats *st) {
    return st->present >= 0 ? dup(st->present) : -1;
}

static void send_fds(int fd, void *p, size_t len, int *fds, size_t count) {
    struct iovec iov = {p, len};
    union {
        struct cmsghdr align;
        char bytes[CMSG_SPACE(32 * sizeof(int))];
    } ctrl;
    struct msghdr m = {.msg_iov = &iov, .msg_iovlen = 1};
    assert(count <= 32);
    if (count) {
        m.msg_control = ctrl.bytes;
        m.msg_controllen = CMSG_SPACE(count * sizeof(int));
        struct cmsghdr *c = CMSG_FIRSTHDR(&m);
        c->cmsg_level = SOL_SOCKET;
        c->cmsg_type = SCM_RIGHTS;
        c->cmsg_len = CMSG_LEN(count * sizeof(int));
        memcpy(CMSG_DATA(c), fds, count * sizeof(int));
    }
    assert(sendmsg(fd, &m, MSG_NOSIGNAL) == (ssize_t)len);
}

static struct iwsc_reply reply(int fd, unsigned op, int out[2]) {
    struct iwsc_reply r;
    struct iovec iov = {&r, sizeof(r)};
    union {
        struct cmsghdr align;
        char bytes[CMSG_SPACE(2 * sizeof(int))];
    } ctrl;
    struct msghdr m = {
        .msg_iov = &iov, .msg_iovlen = 1, .msg_control = ctrl.bytes, .msg_controllen = sizeof(ctrl.bytes)};
    assert(readable(fd, 2000) && recvmsg(fd, &m, MSG_CMSG_CLOEXEC) == sizeof(r));
    assert(!(m.msg_flags & (MSG_CTRUNC | MSG_TRUNC)) && r.h.magic == IWSC_MAGIC && r.h.op == op);
    struct cmsghdr *c = CMSG_FIRSTHDR(&m);
    if (c) {
        assert(out && r.h.fd_count <= 2 && c->cmsg_type == SCM_RIGHTS &&
               c->cmsg_len == CMSG_LEN(r.h.fd_count * sizeof(int)));
        memcpy(out, CMSG_DATA(c), r.h.fd_count * sizeof(int));
    } else
        assert(!r.h.fd_count);
    return r;
}

static struct iwsc_hello hello;
static int open_helper(void) {
    struct sockaddr_un addr = {.sun_family = AF_UNIX, .sun_path = "\0" IWSC_SOCKET};
    int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    assert(fd >= 0 && connect(fd, (struct sockaddr *)&addr,
                              offsetof(struct sockaddr_un, sun_path) + sizeof(IWSC_SOCKET)) == 0);
    send_fds(fd, &hello, sizeof(hello), NULL, 0);
    return fd;
}

static struct iwsc_frame frame(uint64_t gen, uint64_t id) {
    return (struct iwsc_frame){.h = {IWSC_MAGIC, IWSC_FRAME, gen, id, 0, 0},
                               .width = 64,
                               .height = 64,
                               .format = 1,
                               .planes = 1,
                               .stride_px = 80,
                               .modifier = IWSC_OPAQUE_MODIFIER,
                               .crop = {4, 8, 44, 56},
                               .destination = {10, 20, 110, 220}};
}

static void send_frame(int fd, struct iwsc_frame f, int fence, AHardwareBuffer_Desc d) {
    f.h.fd_count = fence >= 0;
    send_fds(fd, &f, sizeof(f), &fence, f.h.fd_count);
    int handle = open("/dev/null", O_RDONLY | O_CLOEXEC);
    assert(handle >= 0);
    send_fds(fd, &d, sizeof(d), &handle, 1);
    close(handle);
}

static ASurfaceTransaction next_tx(void) {
    pthread_mutex_lock(&mock_lock);
    while (!tx.complete)
        pthread_cond_wait(&applied, &mock_lock);
    ASurfaceTransaction t = tx;
    tx.complete = NULL;
    pthread_mutex_unlock(&mock_lock);
    return t;
}

static void complete(ASurfaceTransaction t, bool layer_present, int release, int present) {
    if (t.acquire >= 0)
        close(t.acquire);
    ASurfaceTransactionStats st = {
        .layer = layer_present ? t.layer : NULL, .release = release, .present = present};
    t.complete(t.context, &st);
}

static int fd_count(void) {
    DIR *d = opendir("/proc/self/fd");
    assert(d);
    int n = 0;
    while (readdir(d))
        n++;
    closedir(d);
    return n;
}

static void malformed_rights(void) {
    int n = fd_count(), pair[2];
    assert(socketpair(AF_UNIX, SOCK_SEQPACKET, 0, pair) == 0);
    int many[32];
    for (unsigned i = 0; i < 32; i++)
        many[i] = pair[0];
    union packet p = {.h = {.magic = IWSC_MAGIC, .fd_count = 1}};
    for (int count = 0; count <= 32; count++) {
        int got = -1;
        send_fds(pair[0], &p, sizeof(p), many, count);
        assert((receive(pair[1], &p, sizeof(p), false, &got) > 0) == (count == 1));
        if (got >= 0) {
            assert(fcntl(got, F_GETFD) & FD_CLOEXEC);
            close(got);
        }
    }
    close(pair[0]);
    close(pair[1]);
    assert(fd_count() == n);

    assert(socketpair(AF_UNIX, SOCK_SEQPACKET, 0, pair) == 0);
    char oversized[16385] = {0};
    send_fds(pair[0], oversized, sizeof(oversized), pair, 1);
    assert(!receive_buffer(pair[1])); /* MSG_TRUNC on the opaque native packet */
    close(pair[0]);
    close(pair[1]);
    assert(fd_count() == n);
}

static int occupy_address(int type, const char *name) {
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    size_t n = strlen(name);
    assert(n < sizeof(addr.sun_path));
    memcpy(addr.sun_path + 1, name, n);
    int fd = socket(AF_UNIX, type | SOCK_CLOEXEC, 0);
    assert(fd >= 0 && !bind(fd, (struct sockaddr *)&addr, offsetof(struct sockaddr_un, sun_path) + 1 + n));
    assert(!listen(fd, 1));
    return fd;
}

static void test_listener_recovery(void) {
    int initial = fd_count();
    struct isws_host app = {.mutex = PTHREAD_MUTEX_INITIALIZER};
    int old_presenter = occupy_address(SOCK_STREAM, ISWS_SOCKET_NAME);
    int old_scanout = occupy_address(SOCK_SEQPACKET, IWSC_SOCKET);
    char json[16384], failure[96];
    snprintf(failure, sizeof(failure), "\"listenStage\":\"bind\",\"listenErrno\":%d,\"listenAttempts\":1", EADDRINUSE);
    assert(init_server_state(&app));
    try_listeners();
    assert(test_delayed_frame_ms && g_s.listen_fd < 0 && g_s.listen_status.error == EADDRINUSE);
    assert(presenter_state_json(json, sizeof(json)) && strstr(json, failure));
    assert(strstr(json, "\"scanout\":{\"listening\":false,\"listenStage\":\"waiting-for-presenter\",\"listenErrno\":0,\"listenAttempts\":0"));

    /* A callback from the previous Activity must not start a listener for its successor. */
    presenter_detach();
    assert(init_server_state(&app));
    test_run_delayed_frame();
    assert(!test_delayed_frame_ms && !g_s.listen_status.attempts);
    try_listeners();
    close(old_presenter);
    test_run_delayed_frame();
    int presenter = g_s.listen_fd;
    assert(presenter >= 0 && g_s.listen_status.attempts == 2 && !g_s.listen_status.error);
    assert(s.listener < 0 && s.listen_status.error == EADDRINUSE && s.listen_status.attempts == 1);
    assert(presenter_state_json(json, sizeof(json)));
    const char *scanout_json = strstr(json, "\"scanout\":{\"listening\"");
    assert(scanout_json && strstr(scanout_json, failure));

    presenter_command(APP_CMD_RESUME); /* attempts now, shares the pending callback */
    for (unsigned i = 0; i < BIND_RETRIES; ++i) {
        assert(test_delayed_frame_ms == bind_retry_ms[i]);
        test_run_delayed_frame();
    }
    assert(!test_delayed_frame_ms && s.listen_status.attempts == 2 + BIND_RETRIES);
    close(old_scanout);
    /* A Launch checks the sockets even after backoff expired. Keep the
     * guest worker stopped in this host test using the normal busy gate. */
    isws_launch_opts_t opts;
    isws_launch_opts_default(&opts);
    g_s.stopping = true;
    assert(!presenter_launch(ISWS_APP_AIDOKU, &opts));
    g_s.stopping = false;
    assert(s.listener >= 0 && !s.listen_status.error && !test_delayed_frame_ms);
    assert(g_s.listen_fd == presenter && g_s.listen_status.attempts == 2);
    int scanout = s.listener;
    presenter_command(APP_CMD_RESUME);
    assert(scanout_start() && s.listener == scanout && s.listen_status.attempts == 3 + BIND_RETRIES);
    presenter_detach();

    old_presenter = occupy_address(SOCK_STREAM, ISWS_SOCKET_NAME);
    assert(init_server_state(&app));
    try_listeners();
    close(old_presenter);
    presenter_command(APP_CMD_RESUME); /* recover before the pending callback */
    assert(g_s.listen_fd >= 0 && s.listener >= 0 && test_delayed_frame_ms);
    test_run_delayed_frame();
    assert(!test_delayed_frame_ms && g_s.listen_status.attempts == 2 && s.listen_status.attempts == 1);
    presenter_detach();
    pthread_mutex_destroy(&app.mutex);
    assert(fd_count() == initial);
}

static void test_listener_socket_error(void) {
    struct isws_host app = {.mutex = PTHREAD_MUTEX_INITIALIZER};
    struct rlimit saved, limited;
    assert(init_server_state(&app));
    assert(!getrlimit(RLIMIT_NOFILE, &saved));
    limited = saved;
    limited.rlim_cur = 0;
    assert(!setrlimit(RLIMIT_NOFILE, &limited));
    try_listeners();
    assert(!scanout_start() && errno == EMFILE);
    /* Only address collisions get an automatic retry. */
    assert(!test_delayed_frame_ms && g_s.listen_status.attempts == 1 && g_s.listen_status.error == EMFILE);
    assert(!strcmp(g_s.listen_status.stage, "socket") && !strcmp(s.listen_status.stage, "socket"));
    assert(s.listen_status.attempts == 1 && s.listen_status.error == EMFILE);
    assert(!setrlimit(RLIMIT_NOFILE, &saved));
    presenter_command(APP_CMD_RESUME); /* new foreground event after resource recovery */
    assert(s.listener >= 0 && g_s.listen_fd >= 0 && !test_delayed_frame_ms);
    presenter_detach();
    pthread_mutex_destroy(&app.mutex);
}

/* The SurfaceView is already clear of the status bar and bottom chrome.
 * Check ASurfaceTransaction's actual destination for the two launch presets
 * and installed v2's subsequent fitted HELLO, against the input viewport. */
static void check_inset_viewer_scanout(struct isws_host *app) {
    app->insets_exact = true;
    app->contentRect = (ARect){0, 0, 1440, 2826};
    test_window_resize(app->window, 1440, 2826);
    const uint32_t canvases[][2] = {{1080, 2400}, {1440, 3200}, {1272, 2826}};
    for (size_t i = 0; i < sizeof(canvases) / sizeof(canvases[0]); ++i) {
        uint32_t width = canvases[i][0], height = canvases[i][1];
        g_s.hello.width = width;
        g_s.hello.height = height;
        on_cmd(app, APP_CMD_WINDOW_RESIZED);
        int fd = open_helper();
        struct iwsc_reply r = reply(fd, IWSC_READY, NULL);
        assert(r.canvas_width == width && r.canvas_height == height);
        struct iwsc_frame f = frame(r.h.generation, 1);
        f.crop = (struct iwsc_rect){0, 0, f.width, f.height};
        f.destination = (struct iwsc_rect){0, 0, width, height};
        send_frame(fd, f, -1, desc);
        ASurfaceTransaction t = next_tx();
        assert(t.dst.left == 84 && t.dst.right == 1356 && t.dst.top == 0 && t.dst.bottom == 2826);
        complete(t, true, -1, -1);
        reply(fd, IWSC_COMPLETE, NULL);
        close(fd);
    }
}

static void test_scanout_accept_resilience(void) {
    int initial = fd_count();
    ANativeWindow *w = test_window_create(400, 800);
    isws_info_t map;
    assert(!isws_compute_mapping(400, 800, 200, 400, 0, &map));
    hello = (struct iwsc_hello){.h = {.magic = IWSC_MAGIC, .op = IWSC_HELLO, .value = IWSC_AHB},
                                .guest_pid = (uint32_t)getpid(),
                                .width = 64,
                                .height = 64,
                                .format = 1};

    /* Transient accept4 errors retry with bounded backoff without killing reader. */
    test_accept_errs[0] = EINTR;
    test_accept_errs[1] = EAGAIN;
    test_accept_errs[2] = ECONNABORTED;
    test_accept_errs[3] = EMFILE;
    test_accept_errs[4] = ENFILE;
    test_accept_err_count = 5;
    atomic_store(&test_accept_injected, 0);
    atomic_store(&test_accept_err_idx, 0);

    assert(scanout_start());
    scanout_target(w, getpid(), &map);
    while (atomic_load(&test_accept_injected) < 5) {
        struct timespec brief = {0, 1000000};
        nanosleep(&brief, NULL);
    }
    struct scanout_stats stats;
    scanout_get_stats(&stats);
    assert(stats.listening && !stats.listener.error);
    pthread_mutex_lock(&s.lock);
    assert(s.reader_alive && s.listener >= 0);
    pthread_mutex_unlock(&s.lock);

    int fd = open_helper();
    reply(fd, IWSC_READY, NULL);

    /* Non-transient accept4 error marks reader_alive false cleanly; scanout_start recovers. */
    test_accept_errs[0] = EOPNOTSUPP;
    test_accept_err_count = 1;
    atomic_store(&test_accept_injected, 0);
    atomic_store(&test_accept_err_idx, 0);
    close(fd);

    for (;;) {
        scanout_get_stats(&stats);
        if (!stats.listening) break;
        struct timespec brief = {0, 1000000};
        nanosleep(&brief, NULL);
    }
    assert(stats.listener.error == EOPNOTSUPP && !strcmp(stats.listener.stage, "accept"));
    pthread_mutex_lock(&s.lock);
    assert(!s.reader_alive && s.listener >= 0);
    pthread_mutex_unlock(&s.lock);

    assert(scanout_start());
    scanout_get_stats(&stats);
    assert(stats.listening && !stats.listener.error);
    fd = open_helper();
    reply(fd, IWSC_READY, NULL);
    close(fd);

    scanout_stop();
    scanout_get_stats(&stats);
    assert(!stats.listening);
    pthread_mutex_lock(&s.lock);
    assert(!s.reader_alive && s.listener == -1);
    pthread_mutex_unlock(&s.lock);
    test_window_destroy(w);
    assert(fd_count() == initial);
}

#ifdef IOSWINE_SCANOUT_TIMING
static void test_timing_pacing_60_90_120_and_burst(void) {
    /* 1) Physical display eligibility across 60 Hz, 90 Hz, and 120 Hz (including zeus 8.243 ms). */
    struct timing_display d60 = {TIMING_PHYSICAL, 0, 2, 16666667};
    struct timing_display d90 = {TIMING_PHYSICAL, 0, 3, 11111111};
    struct timing_display d120 = {TIMING_PHYSICAL, 0, 4, 8333333};
    struct timing_display d120_zeus = {TIMING_PHYSICAL, 0, 5, 8243000};
    struct timing_display dpriv60 = {TIMING_PRIVATE, 45, 50, 16666667};
    assert(timing_display_eligible(d60));
    assert(timing_display_eligible(d90));
    assert(timing_display_eligible(d120));
    assert(timing_display_eligible(d120_zeus));
    assert(timing_display_eligible(dpriv60));
    /* Reject non-primary physical displays, invalid modes, and unsupported refresh rates. */
    assert(!timing_display_eligible((struct timing_display){TIMING_PHYSICAL, 1, 2, 16666667}));
    assert(!timing_display_eligible((struct timing_display){TIMING_PHYSICAL, 0, 0, 16666667}));
    assert(!timing_display_eligible((struct timing_display){TIMING_PHYSICAL, 0, 2, 0}));
    assert(!timing_display_eligible((struct timing_display){TIMING_PHYSICAL, 0, 2, 33333333})); /* 30 Hz */
    assert(!timing_display_eligible((struct timing_display){TIMING_PHYSICAL, 0, 2, 20833333})); /* 48 Hz */
    assert(!timing_display_eligible((struct timing_display){TIMING_PRIVATE, 0, 50, 16666667}));

    /* 2) SYNC_IOC_FILE_INFO fence-signal safety margins across 60 / 90 / 120 Hz. */
    int pair[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
    /* 60 Hz physical: signaled / fence-less = 2.0 ms; in-flight = 4.17 ms. */
    assert(timing_prefetch_margin_ns(d60, -1, 2500000) == 2000000);
    atomic_store(&test_fence_status, 1);
    assert(timing_prefetch_margin_ns(d60, pair[0], 2500000) == 2000000);
    atomic_store(&test_fence_status, 0);
    assert(timing_prefetch_margin_ns(d60, pair[0], 3000000) == 16666667 / 4);
    atomic_store(&test_fence_status, -1);
    assert(timing_prefetch_margin_ns(d60, pair[0], 3000000) == 16666667 / 4);

    /* 90 Hz physical: signaled ~1.85 ms; in-flight ~2.78 ms. */
    atomic_store(&test_fence_status, 1);
    int64_t m90_sig = timing_prefetch_margin_ns(d90, pair[0], 2000000);
    assert(m90_sig == 11111111 / 6 && 2000000 > m90_sig);
    atomic_store(&test_fence_status, 0);
    int64_t m90_inf = timing_prefetch_margin_ns(d90, pair[0], 2200000);
    assert(m90_inf == 11111111 / 4 && 2200000 <= m90_inf);

    /* 120 Hz physical (nominal & zeus): signaled ~1.39 ms / 1.37 ms; in-flight ~2.08 ms / 2.06 ms. */
    atomic_store(&test_fence_status, 1);
    int64_t m120_sig = timing_prefetch_margin_ns(d120, pair[0], 1600000);
    assert(m120_sig == 8333333 / 6 && 1600000 > m120_sig);
    assert(timing_prefetch_margin_ns(d120_zeus, pair[0], 1600000) == 8243000 / 6);
    atomic_store(&test_fence_status, 0);
    int64_t m120_inf = timing_prefetch_margin_ns(d120, pair[0], 1600000);
    assert(m120_inf == 8333333 / 4 && 1600000 <= m120_inf);

    /* 60 Hz private virtual display: preserves 5.5 ms in-flight/fence-less, 2.0 ms signaled. */
    assert(timing_prefetch_margin_ns(dpriv60, -1, 4000000) == 5500000);
    atomic_store(&test_fence_status, 0);
    assert(timing_prefetch_margin_ns(dpriv60, pair[0], 4000000) == 5500000);
    atomic_store(&test_fence_status, 1);
    assert(timing_prefetch_margin_ns(dpriv60, pair[0], 4000000) == 2000000);
    atomic_store(&test_fence_status, 0);
    close(pair[0]);
    close(pair[1]);

    /* 3) Sub-period detection (90/120 Hz hosts) + jitter + idle->burst swipe transitions. */
    const int64_t t0 = 10000000000LL;
    const int64_t last_d = t0 + 13000000;
    /* 120 Hz half-period (~8.24 ms) and 90 Hz 2/3-period (~11.11 ms) on 60 Hz private display are skipped. */
    assert(timing_is_sub_period(dpriv60, last_d, last_d + 8243000, t0 + 10000000));
    assert(timing_is_sub_period(dpriv60, last_d, last_d + 11111111, t0 + 10000000));
    /* Full 60 Hz beat with +-1 ms jitter is accepted. */
    assert(!timing_is_sub_period(dpriv60, last_d, last_d + 15500000, t0 + 10000000));
    assert(!timing_is_sub_period(dpriv60, last_d, last_d + 16666667, t0 + 10000000));
    assert(!timing_is_sub_period(dpriv60, last_d, last_d + 17500000, t0 + 10000000));
    /* Physical displays (60/90/120 Hz) never suppress native-cadence beats. */
    assert(!timing_is_sub_period(d60, last_d, last_d + 8333333, t0 + 10000000));
    assert(!timing_is_sub_period(d90, last_d, last_d + 5555555, t0 + 10000000));
    assert(!timing_is_sub_period(d120, last_d, last_d + 4166666, t0 + 10000000));
    /* Idle -> burst swipe transition (> 1 full period elapsed since last_deadline): never stalls first burst frame. */
    assert(!timing_is_sub_period(dpriv60, last_d, last_d + 40000000, last_d + 35000000));
    assert(!timing_is_sub_period(dpriv60, last_d, last_d + 51666667, last_d + 500000000));
    assert(!timing_is_sub_period(dpriv60, last_d, last_d + 2016666670LL, last_d + 2000000000LL));
}
#endif

static atomic_int first_frames;
static void count_first_frame(void) { atomic_fetch_add(&first_frames, 1); }

int main(void) {
    alarm(15);
#ifdef IOSWINE_SCANOUT_TIMING
    test_timing_pacing_60_90_120_and_burst();
#endif
    test_listener_socket_error();
    test_listener_recovery();
    test_scanout_accept_resilience();
    malformed_rights();
    assert(trusted_uid(0) && trusted_uid(geteuid()) && !trusted_uid(geteuid() + 12345));
    int initial = fd_count();
    ANativeWindow *w = test_window_create(400, 800);
    AConfiguration config = {.density = 160};
    struct isws_host app = {
        .config = &config, .window = w, .contentRect = {0, 0, 400, 800}, .mutex = PTHREAD_MUTEX_INITIALIZER};
    assert(init_server_state(&app));
    scanout_start();
    scanout_set_first_frame_listener(count_first_frame);
    hello = (struct iwsc_hello){.h = {.magic = IWSC_MAGIC, .op = IWSC_HELLO, .value = IWSC_AHB},
                                .guest_pid = (uint32_t)getpid(),
                                .width = 64,
                                .height = 64,
                                .format = 1};
    int fd = open_helper();
    reply(fd, IWSC_DECLINED, NULL);
    close(fd); /* no window/guest */
    g_s.have_hello = true;
    g_s.client_pid = getpid();
    g_s.hello.width = 200;
    g_s.hello.height = 400;
    on_cmd(&app, APP_CMD_INIT_WINDOW);
    on_cmd(&app, APP_CMD_RESUME);
    hello.guest_pid++;
    fd = open_helper();
    reply(fd, IWSC_DECLINED, NULL);
    close(fd);
    hello.guest_pid--;
    fd = open_helper();
    struct iwsc_reply r = reply(fd, IWSC_READY, NULL);
    uint64_t gen = r.h.generation;
    assert(gen && r.canvas_width == 200 && r.canvas_height == 400);
    int acquire[2], release[2], present[2], out[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, acquire) == 0 && pipe(release) == 0 && pipe(present) == 0);
    send_frame(fd, frame(gen, 1), acquire[0], desc);
    ASurfaceTransaction t = next_tx();
    assert(t.acquire >= 0 && (fcntl(t.acquire, F_GETFD) & FD_CLOEXEC));
    assert(t.crop.left == 4 && t.crop.bottom == 56);
    /* 400x768 above the 32px gesture strip; guest 200x400 -> 384x768 at x=8. */
    assert(t.dst.left == 27 && t.dst.top == 38 && t.dst.right == 219 && t.dst.bottom == 422);
    assert(!readable(fd, 0)); /* apply is not a completion */
    complete(t, true, -1, present[0]);
    r = reply(fd, IWSC_COMPLETE, out);
    assert(r.h.frame == 1 && !r.released && r.latch_ns == 123456 && r.h.value == IWSC_PRESENT_FD);
    close(out[0]);
    send_frame(fd, frame(gen, 2), -1, desc);
    t = next_tx();
    assert(t.acquire == -1);
    complete(t, true, release[0], present[0]);
    r = reply(fd, IWSC_COMPLETE, out);
    assert(r.h.frame == 2 && r.released == 1 && r.h.value == (IWSC_RELEASE_FD | IWSC_PRESENT_FD));
    assert(atomic_load(&first_frames) == 1); /* frame 1 woke the viewer at once; frame 2 did not */
    struct scanout_stats stats;
    scanout_get_stats(&stats); /* the Status tab's live IWC1 view */
    assert(stats.listening && stats.active && stats.generation == gen && stats.credits == 1);
    assert(stats.canvas_w == 200 && stats.canvas_h == 400 && stats.ahb_w == 64 && stats.ahb_h == 64);
    assert(stats.submitted == 2 && stats.completed == 2 && stats.last_frame == 2 && stats.fps >= 0);
    char mark;
    assert(write(release[1], "r", 1) == 1 && write(present[1], "p", 1) == 1);
    assert(read(out[0], &mark, 1) == 1 && mark == 'r' && read(out[1], &mark, 1) == 1 && mark == 'p');
    close(out[0]);
    close(out[1]);
    struct iwsc_header drain = {.magic = IWSC_MAGIC, .op = IWSC_DRAIN, .generation = gen};
    send_fds(fd, &drain, sizeof(drain), NULL, 0);
    t = next_tx();
    assert(t.detach);
    complete(t, true, -1, -1);
    r = reply(fd, IWSC_COMPLETE, NULL);
    assert(!r.h.frame && r.released == 2 && !r.h.value);
    close(fd);
    scanout_get_stats(&stats);
    assert(!stats.active && stats.submitted == 2);

    /* Reject invalid rectangles, dimensions, plane layout and a regular file
     * masquerading as a sync_file before taking any transaction ownership. */
    struct iwsc_frame invalid = frame(gen, 1);
    invalid.planes = 2;
    assert(!valid_frame(&invalid, &hello, -1));
    invalid = frame(gen, 1);
    invalid.crop.right = 65;
    assert(!valid_frame(&invalid, &hello, -1));
    invalid = frame(gen, 1);
    invalid.width = 32;
    assert(!valid_frame(&invalid, &hello, -1));
    invalid = frame(gen, 1);
    invalid.stride_px = UINT32_MAX;
    assert(!valid_frame(&invalid, &hello, -1));
    invalid = frame(gen, 1);
    assert(!valid_frame(&invalid, &hello, present[0]));
    atomic_store(&test_fence_status, -1);
    assert(!valid_frame(&invalid, &hello, acquire[0]));
    atomic_store(&test_fence_status, 1);
    assert(valid_frame(&invalid, &hello, acquire[0]));
    atomic_store(&test_fence_status, 0);
    assert(valid_frame(&invalid, &hello, acquire[0]));

    fd = open_helper();
    r = reply(fd, IWSC_READY, NULL);
    invalid = frame(r.h.generation, 1);
    invalid.destination.bottom = 401;
    send_frame(fd, invalid, -1, desc);
    reply(fd, IWSC_DECLINED, NULL);
    close(fd);
    fd = open_helper();
    r = reply(fd, IWSC_READY, NULL);
    invalid = frame(r.h.generation, 1);
    send_frame(fd, invalid, -1, desc);
    complete(next_tx(), true, -1, -1);
    reply(fd, IWSC_COMPLETE, NULL);
    send_frame(fd, invalid, -1, desc);
    reply(fd, IWSC_DECLINED, NULL);
    close(fd); /* duplicate ID */

    fd = open_helper();
    r = reply(fd, IWSC_READY, NULL);
    send_frame(fd, frame(r.h.generation, 1), -1, desc);
    complete(next_tx(), true, -1, -1);
    reply(fd, IWSC_COMPLETE, NULL);
    send_frame(fd, frame(r.h.generation, 2), -1, desc);
    complete(next_tx(), true, TEST_FENCE_DUP_FAILED, -1);
    assert(readable(fd, 2000) && read(fd, &mark, 1) == 0);
    close(fd); /* lack of FD table space must not become an immediate recycle */

    fd = open_helper();
    r = reply(fd, IWSC_READY, NULL);
    assert(r.h.generation != gen);
    struct iwsc_frame f = frame(r.h.generation, 1);
    AHardwareBuffer_Desc bad = desc;
    bad.usage &= ~AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY;
    send_frame(fd, f, -1, bad);
    reply(fd, IWSC_DECLINED, NULL);
    close(fd);
    fd = open_helper();
    r = reply(fd, IWSC_READY, NULL);
    send_frame(fd, f, -1, desc);
    reply(fd, IWSC_DECLINED, NULL);
    close(fd); /* previous cookie */
    fd = open_helper();
    r = reply(fd, IWSC_READY, NULL);
    send_frame(fd, frame(r.h.generation, 1), -1, desc);
    t = next_tx();
    on_cmd(&app, APP_CMD_PAUSE);
    assert(g_s.target_revoked);
    assert(readable(fd, 2000) && read(fd, &mark, 1) == 0);
    close(fd);
    on_cmd(&app, APP_CMD_RESUME);
    assert(!g_s.target_revoked);
    fd = open_helper();
    reply(fd, IWSC_DECLINED, NULL);
    close(fd);                  /* one outstanding callback, globally */
    complete(t, false, -1, -1); /* cannot query a dead layer or release to a successor */
    fd = open_helper();
    r = reply(fd, IWSC_READY, NULL);
    send_frame(fd, frame(r.h.generation, 7), -1, desc);
    t = next_tx();
    complete(t, false, -1, -1); /* absent layer stats must not create a release */
    assert(readable(fd, 2000) && read(fd, &mark, 1) == 0);
    close(fd);

    fd = open_helper();
    r = reply(fd, IWSC_READY, NULL);
    drain.generation = r.h.generation;
    presenter_set_viewer_visible(true); /* duplicate lifecycle/mapping notifications leave the peer usable */
    on_cmd(&app, APP_CMD_WINDOW_RESIZED);
    send_frame(fd, frame(r.h.generation, 1), -1, desc);
    complete(next_tx(), true, -1, -1);
    reply(fd, IWSC_COMPLETE, NULL);
    presenter_set_viewer_visible(false); /* the Java launcher covers the guest view */
    assert(readable(fd, 2000) && read(fd, &mark, 1) == 0);
    /* No credits are outstanding. op16's subsequent IWC1 DRAIN write is
     * nevertheless EPIPE because the Android target has been revoked. */
    assert(send(fd, &drain, sizeof(drain), MSG_NOSIGNAL) == -1 && errno == EPIPE);
    close(fd);
    fd = open_helper();
    reply(fd, IWSC_DECLINED, NULL);
    close(fd);
    presenter_set_viewer_visible(true);
    fd = open_helper();
    reply(fd, IWSC_READY, NULL);
    app.contentRect.right = 380;
    on_cmd(&app, APP_CMD_CONTENT_RECT_CHANGED);
    assert(readable(fd, 2000) && read(fd, &mark, 1) == 0);
    close(fd);
    fd = open_helper();
    r = reply(fd, IWSC_READY, NULL);
    send_frame(fd, frame(r.h.generation, 1), -1, desc);
    t = next_tx();
    assert(t.dst.left == 19 && t.dst.top == 58 && t.dst.right == 209 && t.dst.bottom == 438);
    complete(t, true, -1, -1);
    reply(fd, IWSC_COMPLETE, NULL);
    pthread_mutex_lock(&g_s.lock);
    reset_session_locked();
    pthread_mutex_unlock(&g_s.lock);
    assert(readable(fd, 2000) && read(fd, &mark, 1) == 0);
    close(fd);
    fd = open_helper();
    reply(fd, IWSC_DECLINED, NULL);
    close(fd);

    pthread_mutex_lock(&g_s.lock);
    g_s.have_hello = true;
    g_s.client_pid = getpid();
    g_s.hello.width = 200;
    g_s.hello.height = 400;
    refresh_mapping_locked(NULL, NULL);
    pthread_mutex_unlock(&g_s.lock);

    fd = open_helper();
    r = reply(fd, IWSC_READY, NULL);
    f = frame(r.h.generation, 1);
    f.h.fd_count = 1;
    send_fds(fd, &f, sizeof(f), acquire, 1); /* stop while waiting for the native handle */
    on_cmd(&app, APP_CMD_TERM_WINDOW);
    assert(readable(fd, 2000) && read(fd, &mark, 1) == 0);
    close(fd);
    on_cmd(&app, APP_CMD_INIT_WINDOW);
    fd = open_helper();
    r = reply(fd, IWSC_READY, NULL);
    send_frame(fd, frame(r.h.generation, 1), -1, desc);
    t = next_tx();
    finish_server(NULL);
    close(fd);
    assert(init_server_state(&app));
    scanout_start(); /* new Activity, same process */
    g_s.have_hello = true;
    g_s.client_pid = getpid();
    g_s.hello.width = 200;
    g_s.hello.height = 400;
    on_cmd(&app, APP_CMD_INIT_WINDOW);
    on_cmd(&app, APP_CMD_RESUME);
    fd = open_helper();
    reply(fd, IWSC_DECLINED, NULL); /* previous Activity's Binder callback is outstanding */
    close(fd);
    complete(t, false, -1, -1);
    fd = open_helper();
    reply(fd, IWSC_READY, NULL);
    close(fd);
    check_inset_viewer_scanout(&app);
    finish_server(NULL);
    assert(!layers && imports == releases && detaches >= 4 && w->refcount == 1);
    test_window_destroy(w);
    pthread_mutex_destroy(&app.mutex);
    close(acquire[0]);
    close(acquire[1]);
    close(release[0]);
    close(release[1]);
    close(present[0]);
    close(present[1]);
    assert(fd_count() == initial);
    puts("scanout: credential/geometry/lifecycle/sequence/SCM_RIGHTS and delayed release controls passed "
         "(host stubs)");
    return 0;
}
