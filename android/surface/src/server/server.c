/*
 * ioswine-surface server: native presenter core behind a Java Activity.
 *
 * - Draws into the ANativeWindow of the Activity's guest SurfaceView
 *   (presenter_jni.c turns SurfaceHolder/lifecycle callbacks into the
 *   APP_CMD_* commands of presenter_host.h).
 * - Listens on abstract unix socket "@ioswine-surface".
 * - Client sends HELLO (+ memfd via SCM_RIGHTS, 2 buffers), then PRESENT.
 * - Server copies damage rects into the window (BGRA -> RGBA swizzle,
 *   aspect-fit letterbox, nearest-neighbour scale) and acks FRAME_DONE
 *   with the last AChoreographer vsync timestamp.
 * - Input (multi-touch, back key), resize/rotation and focus are sent
 *   back to the client as TOUCH / KEY / INFO / FOCUS messages.
 * - The Java launcher drives launch/stop/import and polls
 *   presenter_state_json(); the core never paints launcher UI.
 *
 * Primary presentation path: ANativeWindow_lock + CPU copy. There is no
 * public BGRA window format (WINDOW_FORMAT_* has no BGRA entry), so the
 * swizzle is unavoidable on this path. See server_egl.c for the
 * experimental (compile-time off) EGL texture-upload path.
 *
 * Logging: __android_log_print, tag "ioswine-surface", no per-frame spam;
 * one line per second of stats, one line per client connect/disconnect.
 */
#define _GNU_SOURCE
#include <android/log.h>
#include <android/native_activity.h>
#include <android/native_window.h>
#include <android/input.h>
#include <android/choreographer.h>
#include <android/configuration.h>

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "protocol.h"
#include "visibility_socket.h"
#include "touch_input.h"
#include "sysinfo.h"
#include "presenter.h"
#include "document_picker.h"
#include "safari_bridge.h"
#include "media_export_bridge.h"
#include "scanout.h"

#define LOG_TAG "ioswine-surface"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

static int64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

/* ------------------------------------------------------------------ */
/* Shared state                                                        */
/* ------------------------------------------------------------------ */

typedef struct {
    bool measured;
    int64_t bundle_kb, persistent_kb, purgeable_kb;
} app_storage_t;

typedef struct {
    pthread_mutex_t draw_lock;     /* outer lock: guards ANativeWindow_lock..unlockAndPost & mem unmap */
    pthread_mutex_t lock;          /* guards state below (never acquire draw_lock while holding lock) */
    pthread_mutex_t send_lock;     /* guards writes, visibility and its peer cursor */
    isws_visibility_t visibility;  /* presenter lifetime */
    isws_visibility_peer_t visibility_peer;

    struct isws_host *app;
    ANativeWindow *window;         /* NULL while no window */
    int32_t window_w, window_h;    /* last known window size */
    ARect content_rect;            /* last valid rectangle and the window it described */
    int32_t content_w, content_h;
    int32_t gesture_px;            /* portrait edge-to-edge fallback */
    bool edge_to_edge;
    int32_t bars_top, bars_bottom; /* system bars drawn over an edge-to-edge window */
    uint32_t rotation;             /* 0/90/180/270, from configuration */
    bool window_format_logged;

    /* Client session (one at a time). */
    int client_fd;                 /* -1 = none; change under lock + send_lock */
    uint64_t client_generation;    /* same locking as client_fd */
    int32_t client_pid;            /* from SO_PEERCRED */
    bool have_hello;
    isws_hello_t hello;
    int memfd;                     /* -1 = none */
    uint8_t *mem;                  /* mmap of memfd, or NULL */
    size_t mem_size;
    bool in_flight[ISWS_NUM_BUFFERS];
    bool have_last_frame;
    uint32_t last_frame_buf_idx;
    int32_t last_buffer_w, last_buffer_h; /* zero when a new mapping requires a full repaint */

    isws_info_t mapping;           /* valid once have_hello && window */
    bool mapping_valid;

    int64_t last_vsync_ns;         /* AChoreographer, 0 = none yet */
    uint64_t vsync_gen;            /* monotonic across stop/start & Activity recreation */
    bool vsync_running;            /* a frame callback for vsync_gen is posted */
    uint64_t touch_session_gen;    /* bumped under lock on session reset/init */

    /* Stats, updated under lock, logged once a second. */
    uint64_t frames_presented;
    uint64_t frames_dropped;
    uint64_t bytes_copied;
    uint64_t touches_sent;
    uint64_t haptics_performed;
    uint64_t haptics_skipped;
    uint32_t status_bar_style;     /* ISWS_STATUS_BAR_*; 0 until the guest reports one */
    uint32_t status_bar_flags;
    uint64_t status_bar_updates;
    bool focused;
    bool resumed;
    bool viewer_visible;           /* the Java launcher does not cover the guest view */
    bool target_revoked;           /* reveal owes this client a fresh INFO */
    int64_t stats_last_log_ns;
    int64_t session_start_ns;
    int64_t fps_win_start_ns;
    uint64_t fps_win_frames;
    double current_fps;

    /* Launcher state (Java UI reads it through presenter_state_json). */
    isws_sysinfo_t sysinfo;
    isws_app_t selected_app;
    isws_app_t launched_app;       /* ISWS_APP_COUNT when not launched by presenter */
    isws_launch_opts_t launch_opts; /* Settings of the next or current presenter launch */
    bool have_launch_opts;         /* launch_opts describe launched_app's session */
    uint64_t storage_generation;   /* changes even when switching A -> B -> A */
    app_storage_t storage[ISWS_APP_COUNT];
    uint32_t storage_pending;      /* 1 << app: measure on a later probe pass */
    int64_t shared_runtime_kb;
    int64_t import_ticket;         /* nonzero pins selected_app until completion */
    bool import_interrupted;       /* a renderer connected during the request */
    int64_t guest_pick_ticket;     /* nonzero while running guest awaits Android SAF */
    uint64_t guest_pick_request_id;
    int guest_pick_client_fd;
    isws_app_t guest_pick_app;
    int64_t safari_ticket;         /* nonzero while running guest awaits Android Custom Tab */
    uint64_t safari_request_id;
    int safari_client_fd;
    int64_t auth_ticket;           /* nonzero while running guest awaits Android Auth Tab */
    uint64_t auth_request_id;
    int auth_client_fd;
    isws_auth_open_t auth_req;     /* pins requested callback for server-side match verification */
    bool launching;                /* owned until the blocking launch.sh returns */
    int launch_pipe[2];            /* close writer to cancel pending su and revoke its exec gate */
    char launch_gate[192];
    int64_t launch_start_ns;
    time_t launch_start_epoch;
    char launch_failure[256];
    bool launch_stop_requested;    /* stop may finish before launch.sh exits */
    bool stopping;
    uint64_t process_generation;   /* bumped when Stop verified the session gone */
    bool purging;                  /* storage helper is emptying caches */
    int32_t last_launch_rc;        /* -1 until a presenter launch has returned */
    char status_msg[128];
    bool have_session_stats;
    uint64_t last_session_frames;
    uint64_t last_session_dropped;
    int64_t last_session_duration_s;
    uint64_t state_serial;         /* bumped on every published change */

    /* Input gesture state (UI thread only). */
    int64_t back_down_ns;
    bool back_long_triggered;

    /* Protected by lock. A storage probe or launch.sh can outlive an Activity. */
    pthread_cond_t probe_cond;
    bool probe_requested;
    bool live_probe_requested;
    bool probe_started;

    int listen_fd;                 /* owned by the attaching thread until socket_thread is joined */
    struct listener_status listen_status;
    atomic_bool running;
} server_state_t;

static server_state_t g_s = {
    .draw_lock = PTHREAD_MUTEX_INITIALIZER,
    .lock = PTHREAD_MUTEX_INITIALIZER,
    .send_lock = PTHREAD_MUTEX_INITIALIZER,
    .probe_cond = PTHREAD_COND_INITIALIZER,
    .listen_fd = -1, .client_fd = -1, .memfd = -1,
    .guest_pick_client_fd = -1, .safari_client_fd = -1, .auth_client_fd = -1,
    .last_launch_rc = -1,
};

static void (*_Atomic g_listener)(void);

static void request_sysinfo_refresh(void);
static void publish_state(void);
static void clear_window(void);
static void redraw_last_frame(void);
static bool start_stop_async(bool force);
static void retry_failed_listeners(void);

/* ------------------------------------------------------------------ */
/* Socket helpers                                                      */
/* ------------------------------------------------------------------ */

static int send_all(int fd, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    while (len > 0) {
        ssize_t n = send(fd, p, len, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

/* Send one framed message (header + payload). Caller holds no lock. */
static int send_msg(int fd, uint16_t type, const uint8_t *payload, uint32_t len) {
    uint8_t hdr[ISWS_HEADER_SIZE];
    isws_encode_header(hdr, type, 0, len);
    pthread_mutex_lock(&g_s.send_lock);
    int r = send_all(fd, hdr, sizeof(hdr));
    if (r == 0 && len > 0) r = send_all(fd, payload, len);
    pthread_mutex_unlock(&g_s.send_lock);
    return r;
}

/* A nonzero generation binds asynchronous data to the originating connection,
 * even when a later connection is assigned the same descriptor number. */
static int send_msg_for_generation(int expected_fd, uint64_t generation, uint16_t type,
                                   const uint8_t *payload, uint32_t len) {
    uint8_t hdr[ISWS_HEADER_SIZE];
    isws_encode_header(hdr, type, 0, len);
    pthread_mutex_lock(&g_s.send_lock);
    int r = -1;
    if (expected_fd >= 0 && g_s.client_fd == expected_fd &&
        (!generation || g_s.client_generation == generation)) {
        r = send_all(expected_fd, hdr, sizeof(hdr));
        if (r == 0 && len > 0) r = send_all(expected_fd, payload, len);
    }
    pthread_mutex_unlock(&g_s.send_lock);
    return r;
}

static int send_msg_if_client(int expected_fd, uint16_t type,
                              const uint8_t *payload, uint32_t len) {
    return send_msg_for_generation(expected_fd, 0, type, payload, len);
}

static int send_error(int fd, uint32_t code, const char *msg) {
    uint8_t buf[256];
    size_t n = isws_encode_error(buf, sizeof(buf), code, msg, strlen(msg));
    return send_msg(fd, ISWS_MSG_ERROR, buf, (uint32_t)n);
}

/* Read exactly len bytes, or -1 on EOF/error. */
static int read_exact(int fd, void *buf, size_t len) {
    uint8_t *p = (uint8_t *)buf;
    while (len > 0) {
        ssize_t n = recv(fd, p, len, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1; /* EOF */
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Presentation                                                        */
/*                                                                     */
/* Window format is WINDOW_FORMAT_RGBA_8888 (no public BGRA window    */
/* format exists), so every copied pixel is swizzled BGRA -> RGBA.    */
/* Damage rects are scaled nearest-neighbour into the letterboxed     */
/* destination rect. Letterbox bars are filled black on each present.  */
/* ------------------------------------------------------------------ */

/* Forward declarations: present_frame (below) refreshes the mapping
 * and re-sends INFO, but the mapping helpers live further down. */
static void refresh_mapping_locked(bool *send_info, isws_info_t *out_info);
static bool compute_window_mapping_locked(int32_t w, int32_t h, isws_info_t *out);
static void send_info_unlocked(int fd, const isws_info_t *info);
static void log_mapping(const char *when, const isws_info_t *m);
static void log_current_mapping(const char *when);

/* The v1 peer remains the input/geometry owner. The optional helper never
 * targets a covered viewer, a paused Activity or a stale session. */
#ifdef IOSWINE_AHB_SCANOUT
extern bool scanout_update_target(ANativeWindow *, int32_t, const isws_info_t *);
#endif
static void update_scanout_locked(void) {
#ifdef IOSWINE_AHB_SCANOUT
    bool available = g_s.resumed && g_s.have_hello && g_s.mapping_valid && g_s.viewer_visible && g_s.window;
    if (available && g_s.client_pid > 0)
        scanout_target(g_s.window, g_s.client_pid, &g_s.mapping);
    else if (scanout_update_target(NULL, 0, NULL))
        g_s.target_revoked = true;
#endif
}

/* Re-offer even an unchanged mapping after revoking scanout. A static guest
 * otherwise deduplicates its last scene and never fills the new target. */
static void republish_target_locked(void) {
    if (!g_s.target_revoked || !g_s.resumed || !g_s.viewer_visible || !g_s.have_hello || !g_s.mapping_valid || !g_s.window) return;
    g_s.target_revoked = false;
    uint8_t msg[ISWS_HEADER_SIZE + ISWS_INFO_PAYLOAD_SIZE];
    size_t n = isws_encode_info(msg + ISWS_HEADER_SIZE, ISWS_INFO_PAYLOAD_SIZE, &g_s.mapping);
    if (!n) return;
    isws_encode_header(msg, ISWS_MSG_INFO, 0, (uint32_t)n);
    pthread_mutex_lock(&g_s.send_lock);
    if (g_s.client_fd >= 0) {
        ssize_t sent;
        do { sent = send(g_s.client_fd, msg, sizeof(msg), MSG_DONTWAIT | MSG_NOSIGNAL); } while (sent < 0 && errno == EINTR);
        if (sent != (ssize_t)sizeof(msg)) shutdown(g_s.client_fd, SHUT_RDWR);
    }
    pthread_mutex_unlock(&g_s.send_lock);
}

#ifdef __ANDROID__
JNIEXPORT void JNICALL Java_org_ioswine_surface_PresenterActivity_timingDisplay(
        JNIEnv *env, jobject activity, jint display, jint mode, jlong period, jboolean vote60) {
#ifdef IOSWINE_SCANOUT_TIMING
    pthread_mutex_lock(&g_s.lock);
    if (g_s.app && g_s.app->activity && atomic_load(&g_s.running) &&
        (*env)->IsSameObject(env, activity, g_s.app->activity->clazz))
        scanout_display(1, display, mode, period, vote60);
    pthread_mutex_unlock(&g_s.lock);
#else
    (void)env; (void)activity; (void)display; (void)mode; (void)period; (void)vote60;
#endif
}
#endif

typedef struct {
    int32_t x, y, w, h;
} px_rect_t;

/* SurfaceFlinger stretches the posted buffer to the window. Project both
 * edges of a rect, not its width and height independently: adjacent bars
 * and frame pixels must share exactly the same raster boundary. */
static int32_t project_edge(int32_t edge, int32_t from, int32_t to) {
    return (int32_t)(((int64_t)edge * to + from / 2) / from);
}

static px_rect_t project_rect(px_rect_t r, int32_t from_w, int32_t from_h,
                              int32_t to_w, int32_t to_h) {
    int32_t x = project_edge(r.x, from_w, to_w);
    int32_t y = project_edge(r.y, from_h, to_h);
    return (px_rect_t){x, y, project_edge(r.x + r.w, from_w, to_w) - x,
                             project_edge(r.y + r.h, from_h, to_h) - y};
}

/* Copy one client row range into the window buffer with swizzle+scale.
 * src: client buffer base; dst: window bits; both described by strides
 * in pixels. frame: destination rect (buffer px). sr: source rect.
 * The destination rect comes from isws_dest_rect, the same rect
 * fill_bars uses, so the blit and the bars can never disagree by a
 * pixel. Source sampling is integer nearest-neighbour via
 * isws_nn_index: exact identity at 1:1, no float truncation dropping
 * the last column or row (019). Pixels are converted with
 * isws_bgra_to_rgba_opaque, so a transparent source pixel becomes
 * white instead of black. */
static void blit_rect(const uint8_t *src, uint32_t src_stride_px,
                      uint32_t *dst, int32_t dst_stride_px,
                      const isws_info_t *map, px_rect_t frame, const isws_rect_t *sr) {
    int32_t fx0 = frame.x, fy0 = frame.y, fx1 = fx0 + frame.w, fy1 = fy0 + frame.h;
    int32_t dx0, dy0, dx1, dy1;
    int32_t fw = frame.w, fh = frame.h;
    if (dst_stride_px <= 0 || !dst || !src || sr->w == 0 || sr->h == 0) return;
    if (map->client_w == 0 || map->client_h == 0) return;
    if (fw <= 0 || fh <= 0) return;
    /* Damage rect (client px) mapped onto the destination rect. The
     * damage rects are already clipped to the frame by
     * isws_expand_damage; the clamps below are defensive. */
    dx0 = fx0 + (int32_t)((int64_t)sr->x * fw / (int64_t)map->client_w);
    dx1 = fx0 + (int32_t)((int64_t)(sr->x + (int32_t)sr->w) * fw / (int64_t)map->client_w);
    dy0 = fy0 + (int32_t)((int64_t)sr->y * fh / (int64_t)map->client_h);
    dy1 = fy0 + (int32_t)((int64_t)(sr->y + (int32_t)sr->h) * fh / (int64_t)map->client_h);
    if (dx0 < fx0) dx0 = fx0;
    if (dy0 < fy0) dy0 = fy0;
    if (dx1 > fx1) dx1 = fx1;
    if (dy1 > fy1) dy1 = fy1;
    if (dx1 <= dx0 || dy1 <= dy0) return;

    for (int32_t dy = dy0; dy < dy1; dy++) {
        /* Nearest neighbour: source row for this destination row. */
        int32_t sy = isws_nn_index(dy, dy0, dy1 - dy0, sr->y, (int32_t)sr->h);
        const uint32_t *srow;
        uint32_t *drow;
        if (sy < 0) sy = 0;
        if (sy >= (int32_t)map->client_h) sy = (int32_t)map->client_h - 1;
        srow = (const uint32_t *)(src + (size_t)sy * src_stride_px * 4u);
        drow = dst + (size_t)dy * (size_t)dst_stride_px;
        for (int32_t dx = dx0; dx < dx1; dx++) {
            int32_t sx = isws_nn_index(dx, dx0, dx1 - dx0, sr->x, (int32_t)sr->w);
            if (sx < 0) sx = 0;
            if (sx >= (int32_t)map->client_w) sx = (int32_t)map->client_w - 1;
            drow[dx] = isws_bgra_to_rgba_opaque(srow[sx]);
        }
    }
}

static void fill_bars(const ANativeWindow_Buffer *buf, px_rect_t frame) {
    uint32_t *dst = buf->bits;
    int32_t stride_px = buf->stride, sw = buf->width, sh = buf->height;
    int32_t fx0 = frame.x, fy0 = frame.y, fx1 = fx0 + frame.w, fy1 = fy0 + frame.h;

    /* Top and bottom bars. */
    for (int32_t y = 0; y < fy0; y++)
        memset(dst + (size_t)y * stride_px, 0, (size_t)sw * 4);
    for (int32_t y = fy1; y < sh; y++)
        memset(dst + (size_t)y * stride_px, 0, (size_t)sw * 4);
    /* Left and right bars (only the frame rows). */
    for (int32_t y = fy0; y < fy1; y++) {
        if (fx0 > 0) memset(dst + (size_t)y * stride_px, 0, (size_t)fx0 * 4);
        if (fx1 < sw)
            memset(dst + (size_t)y * stride_px + fx1, 0,
                   (size_t)(sw - fx1) * 4);
    }
}

/* Tell the Java launcher. Never called with presenter locks held. */
static void publish_state(void) {
    pthread_mutex_lock(&g_s.lock);
    ++g_s.state_serial;
    pthread_mutex_unlock(&g_s.lock);
    void (*listener)(void) = atomic_load(&g_s.running) ? atomic_load(&g_listener) : NULL;
    if (listener) listener();
}

/* With no session the guest view shows black, never a previous app's
 * last frame. The Java launcher covers it until the next HELLO. */
static void clear_window(void) {
    pthread_mutex_lock(&g_s.draw_lock);
    pthread_mutex_lock(&g_s.lock);
    ANativeWindow *win = atomic_load(&g_s.running) && !g_s.have_hello ? g_s.window : NULL;
    if (win) ANativeWindow_acquire(win);
    pthread_mutex_unlock(&g_s.lock);
    ANativeWindow_Buffer wbuf;
    if (win && ANativeWindow_lock(win, &wbuf, NULL) == 0) {
        if (wbuf.bits && wbuf.width > 0 && wbuf.height > 0 && wbuf.stride >= wbuf.width &&
            wbuf.format == WINDOW_FORMAT_RGBA_8888) {
            for (int32_t y = 0; y < wbuf.height; y++)
                memset((uint32_t *)wbuf.bits + (size_t)y * (size_t)wbuf.stride, 0, (size_t)wbuf.width * 4u);
        }
        ANativeWindow_unlockAndPost(win);
    }
    if (win) ANativeWindow_release(win);
    pthread_mutex_unlock(&g_s.draw_lock);
}

/* Log the current mapping if one is valid (snapshot under lock). */
static void log_current_mapping(const char *when) {
    isws_info_t m;
    bool valid;
    pthread_mutex_lock(&g_s.lock);
    m = g_s.mapping;
    valid = g_s.mapping_valid;
    pthread_mutex_unlock(&g_s.lock);
    if (valid) log_mapping(when, &m);
}

/* NULL requests a full redraw of the last guest frame (resize). */
static int present_frame(const isws_present_t *p, uint64_t *bytes_out) {
    *bytes_out = 0;
    pthread_mutex_lock(&g_s.draw_lock);
    pthread_mutex_lock(&g_s.lock);
    ANativeWindow *win = g_s.window;
    if (!win || !g_s.have_hello || !g_s.mem ||
        (!p && (!g_s.have_last_frame || g_s.last_frame_buf_idx >= ISWS_NUM_BUFFERS))) {
        pthread_mutex_unlock(&g_s.lock);
        pthread_mutex_unlock(&g_s.draw_lock);
        return -1;
    }
    uint32_t buf_idx = p ? p->buffer_index : g_s.last_frame_buf_idx;
    isws_hello_t hello = g_s.hello;
    uint8_t *mem = g_s.mem;
    ANativeWindow_acquire(win);
    pthread_mutex_unlock(&g_s.lock);

    ANativeWindow_Buffer wbuf;
    if (ANativeWindow_lock(win, &wbuf, NULL) != 0) {
        ANativeWindow_release(win);
        pthread_mutex_unlock(&g_s.draw_lock);
        return -1;
    }
    if (!wbuf.bits || wbuf.width <= 0 || wbuf.height <= 0 || wbuf.stride < wbuf.width ||
        wbuf.format != WINDOW_FORMAT_RGBA_8888) {
        /* Should not happen: we set RGBA_8888 in setBuffersGeometry.
         * Refuse to write garbage rather than guess the layout. */
        ANativeWindow_unlockAndPost(win);
        ANativeWindow_release(win);
        pthread_mutex_unlock(&g_s.draw_lock);
        LOGW("present: invalid buffer or format %d, frame dropped", wbuf.format);
        return -1;
    }
    /* INFO and MotionEvent use window pixels. A window resize can precede
     * its callback; a differently sized raster alone is not a window resize. */
    int32_t win_w = ANativeWindow_getWidth(win), win_h = ANativeWindow_getHeight(win);
    pthread_mutex_lock(&g_s.lock);
    bool resized = win_w > 0 && win_h > 0 && (win_w != g_s.window_w || win_h != g_s.window_h);
    isws_info_t map = g_s.mapping;
    bool valid = resized ? compute_window_mapping_locked(win_w, win_h, &map) : g_s.mapping_valid;
    bool new_buffer_size = !g_s.have_last_frame || wbuf.width != g_s.last_buffer_w ||
                           wbuf.height != g_s.last_buffer_h;
    int fd = g_s.client_fd;
    pthread_mutex_unlock(&g_s.lock);
    if (!valid) {
        ANativeWindow_unlockAndPost(win);
        ANativeWindow_release(win);
        pthread_mutex_unlock(&g_s.draw_lock);
        return -1;
    }

    int32_t x0, y0, x1, y1;
    isws_dest_rect(&map, &x0, &y0, &x1, &y1);
    px_rect_t frame = project_rect((px_rect_t){x0, y0, x1 - x0, y1 - y0},
                                   map.screen_w, map.screen_h, wbuf.width, wbuf.height);
    uint32_t *dst = wbuf.bits;
    const uint8_t *src = mem + (size_t)buf_idx * hello.stride * hello.height;
    fill_bars(&wbuf, frame);
    if (!p || resized || new_buffer_size) {
        /* Damage refers to the previous geometry. Repaint after a resize. */
        isws_rect_t full = { 0, 0, hello.width, hello.height };
        blit_rect(src, hello.stride / 4, dst, wbuf.stride, &map, frame, &full);
        *bytes_out += (uint64_t)hello.width * hello.height * 4u;
    } else {
        isws_rect_t rects[ISWS_MAX_DAMAGE];
        size_t nrects = isws_expand_damage(p, hello.width, hello.height, rects);
        for (size_t i = 0; i < nrects; i++) {
            blit_rect(src, hello.stride / 4, dst, wbuf.stride, &map, frame, &rects[i]);
            *bytes_out += (uint64_t)rects[i].w * rects[i].h * 4u;
        }
    }
    if (ANativeWindow_unlockAndPost(win) != 0) {
        ANativeWindow_release(win);
        pthread_mutex_unlock(&g_s.draw_lock);
        return -1;
    }
    pthread_mutex_lock(&g_s.lock);
    if (g_s.window == win && g_s.have_hello) {
        if (resized) {
            g_s.window_w = win_w;
            g_s.window_h = win_h;
            g_s.mapping = map;
            g_s.mapping_valid = true;
            update_scanout_locked();
        }
        g_s.have_last_frame = true;
        g_s.last_frame_buf_idx = buf_idx;
        g_s.last_buffer_w = wbuf.width;
        g_s.last_buffer_h = wbuf.height;
        fd = g_s.client_fd;
    } else {
        resized = false;
    }
    pthread_mutex_unlock(&g_s.lock);
    ANativeWindow_release(win);
    if (resized) {
        log_mapping("window-resize", &map);
        send_info_unlocked(fd, &map);
    }
    pthread_mutex_unlock(&g_s.draw_lock);
    return 0;
}

static void redraw_last_frame(void) {
    uint64_t ignored;
    present_frame(NULL, &ignored);
}

/* ------------------------------------------------------------------ */
/* Outbound messages to the client                                     */
/* ------------------------------------------------------------------ */

static void send_info_unlocked(int fd, const isws_info_t *info) {
    if (fd < 0 || !info) return;
    uint8_t buf[ISWS_INFO_PAYLOAD_SIZE];
    size_t n = isws_encode_info(buf, sizeof(buf), info);
    send_msg(fd, ISWS_MSG_INFO, buf, (uint32_t)n);
}

static void send_key(int fd, uint32_t keycode, uint32_t action, int64_t ts) {
    isws_key_t k = { .keycode = keycode, .action = action, .timestamp_ns = ts };
    uint8_t buf[ISWS_KEY_PAYLOAD_SIZE];
    size_t n = isws_encode_key(buf, sizeof(buf), &k);
    send_msg(fd, ISWS_MSG_KEY, buf, (uint32_t)n);
}

static void send_focus(int fd, uint32_t focused) {
    isws_focus_t f = { .focused = focused, .reserved = 0 };
    uint8_t buf[ISWS_FOCUS_PAYLOAD_SIZE];
    size_t n = isws_encode_focus(buf, sizeof(buf), &f);
    send_msg(fd, ISWS_MSG_FOCUS, buf, (uint32_t)n);
}

/* Touch mapper state. The mapper owns the active-pointer table and
 * the letterbox / CANCEL / history rules (touch_input.{c,h});
 * presenter_motion below only decodes the Android action for
 * the pointers presenter_jni.c copied from a MotionEvent.
 * The mapper is fed with the mapping snapshotted at the start of the
 * input event: if the mapping changed since the last event, the mapper
 * cancels any live contacts at their stale positions first. */
static ti_mapper_t g_ti_mapper;
static int g_ti_mapper_ready;
static uint64_t g_ti_local_gen;

/* UI thread only: g_ti_mapper is exclusively mutated on the UI thread. */
static void sync_touch_mapper_ui(uint64_t session_gen) {
    if (!g_ti_mapper_ready) {
        ti_mapper_init(&g_ti_mapper);
        g_ti_mapper_ready = 1;
        g_ti_local_gen = session_gen;
    } else if (g_ti_local_gen != session_gen) {
        ti_mapper_reset(&g_ti_mapper);
        g_ti_local_gen = session_gen;
    }
}

/* One Android MotionEvent (up to TI_MAX_HISTORY + 1 samples per pointer,
 * plus mapping-change CANCELs) leaves the UI thread as one send() under
 * send_lock instead of two blocking syscalls per sample. */
#define TI_EMIT_BATCH 64u
typedef struct {
    int fd;
    uint32_t n;
    uint8_t buf[TI_EMIT_BATCH * (ISWS_HEADER_SIZE + ISWS_TOUCH_PAYLOAD_SIZE)];
} ti_emit_ctx_t;

static void ti_emit_flush(ti_emit_ctx_t *c) {
    if (!c || !c->n) return;
    pthread_mutex_lock(&g_s.lock);
    g_s.touches_sent += c->n;
    pthread_mutex_unlock(&g_s.lock);
    pthread_mutex_lock(&g_s.send_lock);
    (void)send_all(c->fd, c->buf, (size_t)c->n * (ISWS_HEADER_SIZE + ISWS_TOUCH_PAYLOAD_SIZE));
    pthread_mutex_unlock(&g_s.send_lock);
    c->n = 0;
}

static void ti_send_touch(void *ctx, const isws_touch_t *t) {
    ti_emit_ctx_t *c = (ti_emit_ctx_t *)ctx;
    if (!c || c->fd < 0 || !t) return;
    if (c->n == TI_EMIT_BATCH) ti_emit_flush(c);
    uint8_t *p = c->buf + (size_t)c->n * (ISWS_HEADER_SIZE + ISWS_TOUCH_PAYLOAD_SIZE);
    isws_encode_header(p, ISWS_MSG_TOUCH, 0, ISWS_TOUCH_PAYLOAD_SIZE);
    if (isws_encode_touch(p + ISWS_HEADER_SIZE, ISWS_TOUCH_PAYLOAD_SIZE, t) != ISWS_TOUCH_PAYLOAD_SIZE) return;
    c->n++;
}

/* ------------------------------------------------------------------ */
/* IME stub (019 lane 06, skeleton only)                               */
/*                                                                     */
/* The guest view has no Java InputConnection yet, so the Android     */
/* soft keyboard has nowhere to deliver committed text. ime_show() /  */
/* ime_hide() ask the Activity (struct isws_host.soft_input) to show  */
/* or hide it, best effort, and ime_on_text_input() is the entry     */
/* point the follow-up InputConnection work will call (via JNI) for  */
/* every commitText / setComposingText / deleteSurroundingText        */
/* callback. Until that follow-up lands, send_text() is unused by    */
/* live code. Do not delete these: the client side (keyboard.c)       */
/* already speaks ISWS_MSG_TEXT.                                       */
/* ------------------------------------------------------------------ */

static void send_text(int fd, uint32_t kind, uint32_t count,
                      const uint8_t *utf8, size_t utf8_len) {
    isws_text_t t = { .kind = kind, .count = count, .utf8 = utf8,
                      .utf8_len = utf8_len };
    uint8_t buf[ISWS_MAX_PAYLOAD];
    size_t n = isws_encode_text(buf, sizeof(buf), &t);
    if (n > 0) send_msg(fd, ISWS_MSG_TEXT, buf, (uint32_t)n);
}

/* TODO (follow-up task): attach an InputConnection to the guest view and
 * call ime_on_text_input() from its JNI callbacks. Without it, typing on
 * the soft keyboard produces no ISWS_MSG_TEXT traffic. */
__attribute__((unused)) static void ime_on_text_input(const char *utf8, size_t len) {
    int fd;
    if (!utf8 || len == 0) return;
    pthread_mutex_lock(&g_s.lock);
    fd = g_s.client_fd;
    pthread_mutex_unlock(&g_s.lock);
    if (fd >= 0) send_text(fd, ISWS_TEXT_COMMIT, (uint32_t)len,
                           (const uint8_t *)utf8, len);
}

__attribute__((unused)) static void ime_on_composing_text(const char *utf8, size_t len) {
    int fd;
    if (!utf8 || len == 0) return;
    pthread_mutex_lock(&g_s.lock);
    fd = g_s.client_fd;
    pthread_mutex_unlock(&g_s.lock);
    if (fd >= 0) send_text(fd, ISWS_TEXT_MARKED, (uint32_t)len,
                           (const uint8_t *)utf8, len);
}

__attribute__((unused)) static void ime_on_delete(int count) {
    int fd;
    if (count <= 0) return;
    pthread_mutex_lock(&g_s.lock);
    fd = g_s.client_fd;
    pthread_mutex_unlock(&g_s.lock);
    if (fd >= 0) send_text(fd, ISWS_TEXT_DELETE, (uint32_t)count, NULL, 0);
}

/* Called on the guest's reader thread; the hook posts to the UI thread. */
static void ime_request(bool show) {
    struct isws_host *app;
    pthread_mutex_lock(&g_s.lock);
    app = atomic_load(&g_s.running) ? g_s.app : NULL;
    void (*soft_input)(struct isws_host *, bool) = app ? app->soft_input : NULL;
    pthread_mutex_unlock(&g_s.lock);
    if (soft_input) soft_input(app, show);
    LOGI("ime %s requested", show ? "show" : "hide");
}

static void ime_show(void) { ime_request(true); }
static void ime_hide(void) { ime_request(false); }

/* ------------------------------------------------------------------ */
/* Haptic feedback (076)                                               */
/*                                                                     */
/* Routes ISWS_MSG_HAPTIC through Android's public                     */
/* View.performHapticFeedback(int) (1-arg overload, flags=0: no        */
/* FLAG_IGNORE_VIEW_SETTING / FLAG_IGNORE_GLOBAL_SETTING). Android     */
/* automatically enforces Settings.System.HAPTIC_FEEDBACK_ENABLED and  */
/* window attachment; we additionally gate on presenter focus/window   */
/* and intensity > 0. Uses Window.peekDecorView() so calling from      */
/* client_thread never mutates the view hierarchy off the UI thread.   */
/* ------------------------------------------------------------------ */

/* Public android.view.HapticFeedbackConstants values (verified API 34). */
#define ANDROID_HFC_NO_HAPTICS                  (-1)
#define ANDROID_HFC_LONG_PRESS                  0
#define ANDROID_HFC_VIRTUAL_KEY                 1
#define ANDROID_HFC_KEYBOARD_TAP                3
#define ANDROID_HFC_CLOCK_TICK                  4
#define ANDROID_HFC_KEYBOARD_RELEASE            7
#define ANDROID_HFC_CONFIRM                     16
#define ANDROID_HFC_REJECT                      17
#define ANDROID_HFC_GESTURE_THRESHOLD_ACTIVATE  23

/* Effects backed by public HapticFeedbackConstants (API 34).
 * LEGACY_VIBRATE (13) is intentionally unadvertised so guest fallback
 * maps it cleanly to IMPACT_HEAVY without needing VIBRATE permission. */
#define SERVER_HAPTIC_CAPS \
    ((1u << ISWS_HAPTIC_EFFECT_IMPACT_LIGHT)   | \
     (1u << ISWS_HAPTIC_EFFECT_IMPACT_MEDIUM)  | \
     (1u << ISWS_HAPTIC_EFFECT_IMPACT_HEAVY)   | \
     (1u << ISWS_HAPTIC_EFFECT_IMPACT_SOFT)    | \
     (1u << ISWS_HAPTIC_EFFECT_IMPACT_RIGID)   | \
     (1u << ISWS_HAPTIC_EFFECT_SELECTION)      | \
     (1u << ISWS_HAPTIC_EFFECT_NOTIFY_SUCCESS) | \
     (1u << ISWS_HAPTIC_EFFECT_NOTIFY_WARNING) | \
     (1u << ISWS_HAPTIC_EFFECT_NOTIFY_ERROR)   | \
     (1u << ISWS_HAPTIC_EFFECT_LEGACY_PEEK)    | \
     (1u << ISWS_HAPTIC_EFFECT_LEGACY_POP)     | \
     (1u << ISWS_HAPTIC_EFFECT_LEGACY_NOPE))

#define SERVER_READY_FLAGS (ISWS_READY_FLAG_HAPTICS | SERVER_HAPTIC_CAPS | \
                            ISWS_READY_FLAG_VISIBILITY | ISWS_READY_FLAG_DOCPICKER | \
                            ISWS_READY_FLAG_SAFARI | ISWS_READY_FLAG_AUTH_TAB | \
                            ISWS_READY_FLAG_STATUS_BAR | MEB_READY_FLAGS)

static int haptic_effect_to_android_const(uint8_t effect) {
    switch (effect) {
        case ISWS_HAPTIC_EFFECT_IMPACT_LIGHT:   return ANDROID_HFC_CLOCK_TICK;
        case ISWS_HAPTIC_EFFECT_IMPACT_MEDIUM:  return ANDROID_HFC_VIRTUAL_KEY;
        case ISWS_HAPTIC_EFFECT_IMPACT_HEAVY:   return ANDROID_HFC_LONG_PRESS;
        case ISWS_HAPTIC_EFFECT_IMPACT_SOFT:    return ANDROID_HFC_KEYBOARD_RELEASE;
        case ISWS_HAPTIC_EFFECT_IMPACT_RIGID:   return ANDROID_HFC_KEYBOARD_TAP;
        case ISWS_HAPTIC_EFFECT_SELECTION:      return ANDROID_HFC_CLOCK_TICK;
        case ISWS_HAPTIC_EFFECT_NOTIFY_SUCCESS: return ANDROID_HFC_CONFIRM;
        case ISWS_HAPTIC_EFFECT_NOTIFY_WARNING: return ANDROID_HFC_GESTURE_THRESHOLD_ACTIVATE;
        case ISWS_HAPTIC_EFFECT_NOTIFY_ERROR:   return ANDROID_HFC_REJECT;
        case ISWS_HAPTIC_EFFECT_LEGACY_PEEK:    return ANDROID_HFC_CLOCK_TICK;
        case ISWS_HAPTIC_EFFECT_LEGACY_POP:     return ANDROID_HFC_VIRTUAL_KEY;
        case ISWS_HAPTIC_EFFECT_LEGACY_NOPE:    return ANDROID_HFC_REJECT;
        default:                                return ANDROID_HFC_NO_HAPTICS;
    }
}

static bool perform_haptic_feedback(const isws_haptic_t *h) {
    if (!h) return false;
    if (h->intensity <= 0.0f) return false;
    int feedback_const = haptic_effect_to_android_const(h->effect);
    if (feedback_const < 0) return false;

    struct isws_host *app = NULL;
    bool fg = false;
    pthread_mutex_lock(&g_s.lock);
    fg = g_s.focused && g_s.viewer_visible && g_s.window != NULL;
    app = g_s.app;
    pthread_mutex_unlock(&g_s.lock);
    if (!fg || !app || !app->activity) return false;

    ANativeActivity *act = app->activity;
    JavaVM *vm = act->vm;
    jobject activity_obj = act->clazz;
    if (!vm || !activity_obj) return false;

    JNIEnv *env = NULL;
    bool attached = false;
    jint gr = (*vm)->GetEnv(vm, (void **)&env, JNI_VERSION_1_6);
    if (gr == JNI_EDETACHED) {
        if ((*vm)->AttachCurrentThread(vm, &env, NULL) != JNI_OK || !env) {
            return false;
        }
        attached = true;
    } else if (gr != JNI_OK || !env) {
        return false;
    }

    bool performed = false;
    jclass act_cls = (*env)->GetObjectClass(env, activity_obj);
    jmethodID get_win = (act_cls && !(*env)->ExceptionCheck(env))
        ? (*env)->GetMethodID(env, act_cls, "getWindow", "()Landroid/view/Window;")
        : NULL;
    jobject win = (get_win && !(*env)->ExceptionCheck(env))
        ? (*env)->CallObjectMethod(env, activity_obj, get_win)
        : NULL;
    jclass win_cls = (win && !(*env)->ExceptionCheck(env))
        ? (*env)->GetObjectClass(env, win)
        : NULL;
    jmethodID peek_decor = (win_cls && !(*env)->ExceptionCheck(env))
        ? (*env)->GetMethodID(env, win_cls, "peekDecorView", "()Landroid/view/View;")
        : NULL;
    jobject decor = (peek_decor && !(*env)->ExceptionCheck(env))
        ? (*env)->CallObjectMethod(env, win, peek_decor)
        : NULL;
    jclass view_cls = (decor && !(*env)->ExceptionCheck(env))
        ? (*env)->GetObjectClass(env, decor)
        : NULL;
    jmethodID perform_mid = (view_cls && !(*env)->ExceptionCheck(env))
        ? (*env)->GetMethodID(env, view_cls, "performHapticFeedback", "(I)Z")
        : NULL;
    if (perform_mid && !(*env)->ExceptionCheck(env)) {
        jboolean ok = (*env)->CallBooleanMethod(env, decor, perform_mid,
                                                (jint)feedback_const);
        if (!(*env)->ExceptionCheck(env) && ok == JNI_TRUE) {
            performed = true;
        }
    }
    if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
    }
    if (view_cls) (*env)->DeleteLocalRef(env, view_cls);
    if (decor) (*env)->DeleteLocalRef(env, decor);
    if (win_cls) (*env)->DeleteLocalRef(env, win_cls);
    if (win) (*env)->DeleteLocalRef(env, win);
    if (act_cls) (*env)->DeleteLocalRef(env, act_cls);
    if (attached) (*vm)->DetachCurrentThread(vm);
    return performed;
}

/* iPhone17,3 portrait safe area (fakeboard_names.h): 59 pt above and
 * 34 pt below the content of the 852 pt screen. */
#define GUEST_SAFE_TOP_FRAC    (59.0 / 852.0)
#define GUEST_SAFE_BOTTOM_FRAC (34.0 / 852.0)

/* Edge to edge, the guest's own status bar strip belongs under Android's
 * status bar: top-align the frame and leave the letterbox slack under the
 * home indicator. Move down only as far as a status bar taller than the
 * guest's top safe area needs, and keep a tall navigation bar off content. */
static void align_under_bars_locked(isws_info_t *m, int32_t avail_h) {
    double dh = (double)m->client_h * (double)m->scale;
    double slack = (double)avail_h - dh;
    if (!(slack > 0.0)) return;
    double lo = (double)g_s.bars_top - dh * GUEST_SAFE_TOP_FRAC;
    double below = (double)g_s.bars_bottom - dh * GUEST_SAFE_BOTTOM_FRAC;
    double hi = slack - (below > 0.0 ? below : 0.0);
    if (lo < 0.0) lo = 0.0;
    double y = lo <= hi ? lo : (lo + hi) * 0.5;
    if (y > slack) y = slack;
    if (y < 0.0) y = 0.0;
    m->offset_y = (float)(int64_t)y;
}

static bool compute_window_mapping_locked(int32_t w, int32_t h, isws_info_t *out) {
    if (w <= 0 || h <= 0) return false;
    /* A resize can precede a new contentRect. Keep measured edge distances
     * on same-orientation resizes, but never transplant a side bar across a
     * rotation or consume the entire window with stale insets. */
    ARect inset = {0};
    if (g_s.content_w > 0 && (w > h) == (g_s.content_w > g_s.content_h)) {
        ARect r = g_s.content_rect;
        inset = (ARect){r.left, r.top, g_s.content_w - r.right, g_s.content_h - r.bottom};
        if (inset.left >= w - inset.right || inset.top >= h - inset.bottom)
            inset = (ARect){0};
    }
    /* The mandatory portrait gesture strip can exceed the visible nav bar.
     * Keep its existing 32dp minimum, but don't guess an extra bottom bar
     * in landscape or when Android reports navigation on the side. */
    if (w < h && !inset.left && !inset.right && inset.bottom < g_s.gesture_px &&
        g_s.gesture_px < h - inset.top)
        inset.bottom = g_s.gesture_px;

    if (isws_compute_mapping(w - inset.left - inset.right, h - inset.top - inset.bottom,
                             g_s.hello.width, g_s.hello.height, g_s.rotation, out) != 0)
        return false;
    if (g_s.edge_to_edge && w < h) align_under_bars_locked(out, h - inset.top - inset.bottom);
    out->screen_w = w;
    out->screen_h = h;
    out->offset_x += inset.left;
    out->offset_y += inset.top;
    return true;
}

/* Recompute the mapping from the current window + hello. Sets *send_info to true
 * and copies the new mapping into *out_info if it changed and client is ready.
 * Caller holds g_s.lock. Caller sends INFO after unlocking g_s.lock. */
static void refresh_mapping_locked(bool *send_info, isws_info_t *out_info) {
    if (send_info) *send_info = false;
    isws_info_t m;
    if (!g_s.have_hello || !g_s.window ||
        !compute_window_mapping_locked(g_s.window_w, g_s.window_h, &m)) {
        g_s.mapping_valid = false;
        update_scanout_locked();
        return;
    }
    bool changed = !g_s.mapping_valid ||
                   memcmp(&m, &g_s.mapping, sizeof(m)) != 0;
    if (changed) g_s.last_buffer_w = g_s.last_buffer_h = 0;
    g_s.mapping = m;
    g_s.mapping_valid = true;
    update_scanout_locked();
    if (changed && g_s.client_fd >= 0) {
        if (g_s.resumed && g_s.viewer_visible) g_s.target_revoked = false;
        if (send_info) *send_info = true;
        if (out_info) *out_info = m;
    }
}

/* Log one mapping as the full geometry chain (020): window, client
 * frame, scale, offsets and the integer dest rect. One line per
 * mapping change is enough to prove on device which link of the
 * chain is wrong: window WxH, hello WxH, scale, offsets, dest. */
static void log_mapping(const char *when, const isws_info_t *m) {
    int32_t x0, y0, x1, y1;
    if (!m) return;
    isws_dest_rect(m, &x0, &y0, &x1, &y1);
    LOGI("geometry %s: window=%ux%u client=%ux%u scale=%.2f offset=%.0f,%.0f dest=[%d,%d)x[%d,%d)",
         when ? when : "?", m->screen_w, m->screen_h, m->client_w,
         m->client_h, (double)m->scale, (double)m->offset_x,
         (double)m->offset_y, x0, x1, y0, y1);
}

/* ------------------------------------------------------------------ */
/* Client session                                                      */
/* ------------------------------------------------------------------ */

/* Caller holds g_s.lock. A publisher holding send_lock sees exactly one
 * connection and its cursor; a replaced reader cannot subscribe its successor. */
static void set_client_fd_locked(int fd) {
    pthread_mutex_lock(&g_s.send_lock);
    g_s.client_fd = fd;
    if (fd >= 0 && ++g_s.client_generation == 0) ++g_s.client_generation;
    g_s.visibility_peer = (isws_visibility_peer_t){0};
    pthread_mutex_unlock(&g_s.send_lock);
}

static void reset_session_locked(void) {
    scanout_target(NULL, 0, NULL);
    g_s.target_revoked = false;
    if (g_s.have_hello) {
        g_s.have_session_stats = true;
        g_s.last_session_frames = g_s.frames_presented;
        g_s.last_session_dropped = g_s.frames_dropped;
        g_s.last_session_duration_s = g_s.session_start_ns > 0
                                          ? (now_ns() - g_s.session_start_ns) / 1000000000LL
                                          : 0;
    }
    if (g_s.mem) {
        munmap(g_s.mem, g_s.mem_size);
        g_s.mem = NULL;
        g_s.mem_size = 0;
    }
    if (g_s.memfd >= 0) {
        close(g_s.memfd);
        g_s.memfd = -1;
    }
    if (g_s.client_fd >= 0) {
        shutdown(g_s.client_fd, SHUT_RDWR); /* the reader owns and closes its fd */
        set_client_fd_locked(-1);
    }
    g_s.client_pid = 0;
    g_s.have_hello = false;
    g_s.status_bar_style = 0;
    g_s.status_bar_flags = 0;
    g_s.mapping_valid = false;
    g_s.have_last_frame = false;
    g_s.guest_pick_ticket = 0;
    g_s.guest_pick_request_id = 0;
    g_s.guest_pick_client_fd = -1;
    g_s.guest_pick_app = ISWS_APP_COUNT;
    g_s.safari_ticket = 0;
    g_s.safari_request_id = 0;
    g_s.safari_client_fd = -1;
    g_s.auth_ticket = 0;
    g_s.auth_request_id = 0;
    g_s.auth_client_fd = -1;
    memset(&g_s.auth_req, 0, sizeof(g_s.auth_req));
    meb_reset();
    /* Reader thread never mutates g_ti_mapper (UI-thread owned); bump
     * touch_session_gen so the UI thread resets g_ti_mapper before use. */
    ++g_s.touch_session_gen;
    memset(g_s.in_flight, 0, sizeof(g_s.in_flight));
    memset(&g_s.hello, 0, sizeof(g_s.hello));
}

/* ------------------------------------------------------------------ */
/* Background launcher / stats workers                                 */
/* ------------------------------------------------------------------ */

static void request_sysinfo_refresh(void) {
    pthread_mutex_lock(&g_s.lock);
    if (atomic_load(&g_s.running)) {
        g_s.probe_requested = true;
        pthread_cond_signal(&g_s.probe_cond);
    }
    pthread_mutex_unlock(&g_s.lock);
}

/* The selected app first; otherwise one app still waiting for a measurement. */
static isws_app_t probe_app_locked(void) {
    uint32_t pending = g_s.storage_pending & ((1u << ISWS_APP_COUNT) - 1u);
    if (!pending || (pending & (1u << g_s.selected_app))) return g_s.selected_app;
    for (int app = 0; app < ISWS_APP_COUNT; ++app)
        if (pending & (1u << app)) return (isws_app_t)app;
    return g_s.selected_app;
}

static void *probe_thread(void *arg) {
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&g_s.lock);
        while (!g_s.probe_requested && !g_s.live_probe_requested && atomic_load(&g_s.running)) {
            pthread_cond_wait(&g_s.probe_cond, &g_s.lock);
        }
        if (!atomic_load(&g_s.running)) {
            g_s.probe_started = false;
            pthread_mutex_unlock(&g_s.lock);
            return NULL;
        }
        bool live_only = !g_s.probe_requested;
        g_s.probe_requested = g_s.live_probe_requested = false;
        isws_app_t app = probe_app_locked();
        uint64_t generation = g_s.storage_generation, processes = g_s.process_generation;
        isws_sysinfo_t tmp = g_s.sysinfo;
        pthread_mutex_unlock(&g_s.lock);

        if (live_only) {
            if (!isws_sysinfo_collect_live(&tmp)) continue;
        } else isws_sysinfo_collect(&tmp, app);
        pthread_mutex_lock(&g_s.lock);
        if (processes != g_s.process_generation) {
            /* Sampled before Stop finished: it would resurrect a busy launcher. */
            g_s.probe_requested = true;
            pthread_mutex_unlock(&g_s.lock);
            continue;
        }
        if (generation != g_s.storage_generation) {
            pthread_mutex_unlock(&g_s.lock);
            continue; /* the Activity, selection or storage contents changed */
        }
        g_s.sysinfo = tmp;
        if (live_only) {
            pthread_mutex_unlock(&g_s.lock);
            publish_state();
            continue;
        }
        if ((unsigned)tmp.storage_app < ISWS_APP_COUNT) {
            g_s.storage[tmp.storage_app] = (app_storage_t){true, tmp.bundle_kb, tmp.persistent_kb, tmp.purgeable_kb};
            if (tmp.shared_runtime_kb >= 0) g_s.shared_runtime_kb = tmp.shared_runtime_kb;
        }
        g_s.storage_pending &= ~(1u << app); /* measured, or unmeasurable without root */
        if (g_s.storage_pending) g_s.probe_requested = true;
        if (strcmp(g_s.status_msg, "Refreshing...") == 0) g_s.status_msg[0] = '\0';
        /* A slow or interrupted su probe (busy phone, multi-MB run logs) must
         * not stick as "no root" with only the built-in apps: retry a few
         * times with a short backoff. */
        static unsigned no_root_retries;
        bool retry_root = false;
        if (tmp.root_available) no_root_retries = 0;
        else if (no_root_retries < 6) { no_root_retries++; retry_root = true; }
        pthread_mutex_unlock(&g_s.lock);
        publish_state();
        if (retry_root) {
            sleep(2u * no_root_retries);
            request_sysinfo_refresh();
        }
    }
}

static void *launch_thread(void *arg) {
    isws_app_t app = (isws_app_t)(intptr_t)arg;
    char err[256] = {0};
    pthread_mutex_lock(&g_s.lock);
    isws_launch_opts_t opts = g_s.launch_opts; /* fixed until launching is cleared */
    bool cancelled = g_s.launch_stop_requested;
    pthread_mutex_unlock(&g_s.lock);
    int rc = cancelled ? 143 : isws_launch_app_blocking(app, &opts, g_s.launch_pipe[0], g_s.launch_gate, err, sizeof(err));
    LOGI("launch.sh (%s) finished rc=%d msg=%s", isws_app_name(app), rc, err);

    pthread_mutex_lock(&g_s.lock);
    close(g_s.launch_pipe[0]);
    if (g_s.launch_pipe[1] >= 0) close(g_s.launch_pipe[1]);
    g_s.launching = false;
    g_s.launched_app = ISWS_APP_COUNT;
    g_s.last_launch_rc = rc;
    if ((unsigned)app < ISWS_APP_COUNT) g_s.storage_pending |= 1u << app;
    if (!g_s.launch_stop_requested) {
        if (rc != 0) {
            const char *why = err;
            const isws_sysinfo_t *sys = &g_s.sysinfo;
            if (!*why && sys->log_start_epoch >= g_s.launch_start_epoch) {
                if (*sys->last_crash) why = sys->last_crash;
                else if (sys->trustd_running && !sys->last_trustd_active) why = "last seen starting trustd";
                else if (sys->loader_running) why = "last seen loading the app";
                else if (sys->metal_helper_running) why = "last seen starting the GPU helper";
            }
            snprintf(g_s.launch_failure, sizeof(g_s.launch_failure), "%s failed (exit %d · %llds)%s%.150s",
                     isws_app_name(app), rc, (long long)((now_ns() - g_s.launch_start_ns) / 1000000000),
                     *why ? " · " : "", why);
            g_s.status_msg[0] = '\0';
        } else {
            g_s.status_msg[0] = '\0';
        }
    }
    g_s.launch_stop_requested = false;
    pthread_mutex_unlock(&g_s.lock);

    request_sysinfo_refresh();
    publish_state();
    return NULL;
}

/* Caller holds g_s.lock. A launcher button may act on a stale snapshot. */
static bool guest_stopped_locked(void) {
    return !g_s.launching && !g_s.stopping && g_s.client_fd < 0 &&
           !g_s.have_hello && !g_s.sysinfo.loader_running && !g_s.sysinfo.launch_sh_running &&
           !g_s.sysinfo.trustd_running && !g_s.sysinfo.metal_helper_running && !g_s.sysinfo.av_helper_running;
}

static bool launcher_idle_locked(void) {
    return guest_stopped_locked() && !g_s.import_ticket && !g_s.purging;
}

static bool can_import_locked(void) {
    return atomic_load(&g_s.running) && launcher_idle_locked() &&
           g_s.sysinfo.probed && g_s.sysinfo.root_available;
}

int document_import_target(void) {
    if (!atomic_load(&g_s.running)) return -1;
    pthread_mutex_lock(&g_s.lock);
    int app = can_import_locked() ? (int)g_s.selected_app : -1;
    pthread_mutex_unlock(&g_s.lock);
    return app;
}

bool document_import_valid(int64_t ticket) {
    if (!ticket || !atomic_load(&g_s.running)) return false;
    pthread_mutex_lock(&g_s.lock);
    bool valid = ticket == g_s.import_ticket && !g_s.import_interrupted && guest_stopped_locked();
    pthread_mutex_unlock(&g_s.lock);
    return valid;
}

bool document_import_finish(int64_t ticket, const char *message) {
    if (!ticket || !atomic_load(&g_s.running)) return false;
    pthread_mutex_lock(&g_s.lock);
    bool accepted = g_s.import_ticket == ticket;
    if (accepted) {
        g_s.import_ticket = 0;
        ++g_s.storage_generation;
        g_s.sysinfo.storage_app = ISWS_APP_COUNT;
        g_s.storage_pending |= 1u << g_s.selected_app;
        snprintf(g_s.status_msg, sizeof(g_s.status_msg), "%s", message);
    }
    pthread_mutex_unlock(&g_s.lock);
    if (accepted) {
        request_sysinfo_refresh();
        publish_state();
    }
    return accepted;
}

bool document_import_start(isws_app_t expected) {
    static int64_t next_ticket; /* process lifetime; not reset on Activity recreation */
    if (!atomic_load(&g_s.running)) return false;
    pthread_mutex_lock(&g_s.lock);
    if (!can_import_locked() || expected != g_s.selected_app) {
        pthread_mutex_unlock(&g_s.lock);
        return false;
    }
    int64_t ticket = g_s.import_ticket = ++next_ticket;
    g_s.import_interrupted = false;
    ANativeActivity *activity = g_s.app->activity;
    snprintf(g_s.status_msg, sizeof(g_s.status_msg), "Import to %s Documents", isws_app_name(expected));
    pthread_mutex_unlock(&g_s.lock);
    publish_state();
    if (!document_picker_open(activity, ticket, expected)) {
        document_import_finish(ticket, "Android file picker unavailable");
        return false;
    }
    return true;
}

static bool arg_ends_with_exe(const char *arg, const char *suffix) {
    size_t alen = strlen(arg);
    size_t slen = strlen(suffix);
    if (alen < slen) return false;
    if (strcmp(arg + alen - slen, suffix) != 0) return false;
    return alen == slen || arg[alen - slen - 1] == '/';
}

/* Identify which allowlisted guest container owns the connected peer.
 * Never trust a client-supplied path: use the presenter's own launched_app or
 * verify the kernel-owned /proc/<pid>/cmdline against the allowlisted bundles. */
static isws_app_t resolve_guest_app_locked(void) {
    if (g_s.launched_app < ISWS_APP_COUNT) return g_s.launched_app;
    if (g_s.client_pid <= 0) return ISWS_APP_COUNT;
    char path[64], buf[512];
    snprintf(path, sizeof(path), "/proc/%d/cmdline", (int)g_s.client_pid);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return ISWS_APP_COUNT;
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return ISWS_APP_COUNT;
    buf[n] = '\0';
    static const char *const exes[ISWS_APP_COUNT] = {
        [ISWS_APP_AIDOKU] = "Aidoku.app/Aidoku",
        [ISWS_APP_YATTEE] = "Yattee.app/Yattee",
        [ISWS_APP_FEATHER] = "Feather.app/Feather",
    };
    isws_app_t matched = ISWS_APP_COUNT;
    for (size_t off = 0; off < (size_t)n; ) {
        const char *arg = buf + off;
        size_t len = strlen(arg);
        for (int app = 0; app < ISWS_APP_COUNT; ++app) {
            if (arg_ends_with_exe(arg, exes[app])) {
                if (matched != ISWS_APP_COUNT && matched != (isws_app_t)app)
                    return ISWS_APP_COUNT; /* ambiguous */
                matched = (isws_app_t)app;
            }
        }
        off += len + 1;
    }
    return matched;
}

static void send_docpicker_reply(int fd, uint64_t request_id, uint32_t status,
                                 uint32_t flags, const char *subdir, const char *leaf) {
    isws_docpicker_reply_t r;
    memset(&r, 0, sizeof(r));
    r.request_id = request_id;
    r.status = status;
    if (status == ISWS_DOCPICKER_STATUS_OK && subdir && leaf) {
        size_t slen = strlen(subdir);
        size_t llen = strlen(leaf);
        if (slen == ISWS_DOCPICKER_SUBDIR_LEN && llen > 0 && llen <= ISWS_DOCPICKER_MAX_LEAF) {
            r.flags = flags;
            r.subdir_len = (uint16_t)slen;
            r.leaf_len = (uint16_t)llen;
            memcpy(r.subdir, subdir, slen);
            memcpy(r.leaf, leaf, llen);
        } else {
            r.status = ISWS_DOCPICKER_STATUS_ERROR;
        }
    } else if (status == ISWS_DOCPICKER_STATUS_OK) {
        r.status = ISWS_DOCPICKER_STATUS_ERROR;
    }
    uint8_t buf[ISWS_DOCPICKER_REPLY_MAX_SIZE];
    size_t n = isws_encode_docpicker_reply(buf, sizeof(buf), &r);
    if (n == 0) {
        memset(&r, 0, sizeof(r));
        r.request_id = request_id;
        r.status = ISWS_DOCPICKER_STATUS_ERROR;
        n = isws_encode_docpicker_reply(buf, sizeof(buf), &r);
    }
    if (n > 0) send_msg(fd, ISWS_MSG_DOCPICKER_REPLY, buf, (uint32_t)n);
}

bool document_guest_import_valid(int64_t ticket) {
    if (!ticket || !atomic_load(&g_s.running)) return false;
    pthread_mutex_lock(&g_s.lock);
    bool valid = ticket == g_s.guest_pick_ticket && g_s.have_hello &&
                 g_s.client_fd >= 0 && g_s.client_fd == g_s.guest_pick_client_fd;
    pthread_mutex_unlock(&g_s.lock);
    return valid;
}

bool document_guest_import_finish(int64_t ticket, uint32_t status,
                                  const char *subdir, const char *leaf,
                                  const char *message) {
    (void)message;
    if (!ticket) return false;
    uint64_t request_id = 0;
    int fd = -1;
    pthread_mutex_lock(&g_s.lock);
    bool accepted = g_s.guest_pick_ticket == ticket;
    if (accepted) {
        request_id = g_s.guest_pick_request_id;
        if (g_s.have_hello && g_s.client_fd >= 0 && g_s.client_fd == g_s.guest_pick_client_fd) {
            fd = g_s.client_fd;
        }
        g_s.guest_pick_ticket = 0;
        g_s.guest_pick_request_id = 0;
        g_s.guest_pick_client_fd = -1;
        g_s.guest_pick_app = ISWS_APP_COUNT;
    }
    pthread_mutex_unlock(&g_s.lock);
    if (accepted && fd >= 0 && request_id != 0) {
        uint32_t reply_flags = (status == ISWS_DOCPICKER_STATUS_OK)
            ? ISWS_DOCPICKER_REPLY_FLAG_READONLY : 0u;
        send_docpicker_reply(fd, request_id, status, reply_flags, subdir, leaf);
    }
    return accepted;
}

static void send_safari_closed(int fd, uint64_t request_id, uint32_t status) {
    isws_safari_closed_t c;
    c.request_id = request_id;
    c.status = status <= ISWS_SAFARI_STATUS_ERROR ? status : ISWS_SAFARI_STATUS_ERROR;
    c.reserved = 0u;
    uint8_t buf[ISWS_SAFARI_CLOSED_PAYLOAD_SIZE];
    size_t n = isws_encode_safari_closed(buf, sizeof(buf), &c);
    if (n > 0) send_msg_if_client(fd, ISWS_MSG_SAFARI_CLOSED, buf, (uint32_t)n);
}

bool safari_bridge_valid(int64_t ticket) {
    if (!ticket || !atomic_load(&g_s.running)) return false;
    pthread_mutex_lock(&g_s.lock);
    bool valid = ticket == g_s.safari_ticket && g_s.have_hello &&
                 g_s.client_fd >= 0 && g_s.client_fd == g_s.safari_client_fd;
    pthread_mutex_unlock(&g_s.lock);
    return valid;
}

bool safari_bridge_finish(int64_t ticket, uint32_t status) {
    if (!ticket) return false;
    uint64_t request_id = 0;
    int fd = -1;
    pthread_mutex_lock(&g_s.lock);
    bool accepted = g_s.safari_ticket == ticket;
    if (accepted) {
        request_id = g_s.safari_request_id;
        if (g_s.have_hello && g_s.client_fd >= 0 && g_s.client_fd == g_s.safari_client_fd) {
            fd = g_s.client_fd;
        }
        g_s.safari_ticket = 0;
        g_s.safari_request_id = 0;
        g_s.safari_client_fd = -1;
    }
    pthread_mutex_unlock(&g_s.lock);
    if (accepted && fd >= 0 && request_id != 0) {
        send_safari_closed(fd, request_id, status);
    }
    return accepted;
}

static void send_auth_done(int fd, uint64_t generation, uint64_t request_id, uint32_t status,
                           const char *callback_url) {
    isws_auth_done_t d;
    memset(&d, 0, sizeof(d));
    d.request_id = request_id;
    d.status = status <= ISWS_AUTH_STATUS_ERROR ? status : ISWS_AUTH_STATUS_ERROR;
    d.reserved = 0u;
    if (d.status == ISWS_AUTH_STATUS_OK && callback_url) {
        size_t ulen = strlen(callback_url);
        if (ulen > 0u && ulen <= ISWS_AUTH_MAX_URL) {
            d.url_len = (uint16_t)ulen;
            memcpy(d.url, callback_url, ulen);
            d.url[ulen] = '\0';
        } else {
            d.status = ISWS_AUTH_STATUS_ERROR;
        }
    } else if (d.status == ISWS_AUTH_STATUS_OK) {
        d.status = ISWS_AUTH_STATUS_ERROR;
    }
    uint8_t buf[ISWS_AUTH_DONE_MAX_SIZE];
    size_t n = isws_encode_auth_done(buf, sizeof(buf), &d);
    if (n == 0) {
        memset(&d, 0, sizeof(d));
        d.request_id = request_id;
        d.status = ISWS_AUTH_STATUS_ERROR;
        n = isws_encode_auth_done(buf, sizeof(buf), &d);
    }
    if (n > 0) send_msg_for_generation(fd, generation, ISWS_MSG_AUTH_DONE, buf, (uint32_t)n);
}

bool auth_bridge_valid(int64_t ticket) {
    if (!ticket || !atomic_load(&g_s.running)) return false;
    pthread_mutex_lock(&g_s.lock);
    bool valid = ticket == g_s.auth_ticket && g_s.have_hello &&
                 g_s.client_fd >= 0 && g_s.client_fd == g_s.auth_client_fd;
    pthread_mutex_unlock(&g_s.lock);
    return valid;
}

bool auth_bridge_finish(int64_t ticket, uint32_t status, const char *callback_url) {
    if (!ticket) return false;
    uint64_t request_id = 0;
    uint64_t generation = 0;
    int fd = -1;
    isws_auth_open_t req;
    memset(&req, 0, sizeof(req));
    pthread_mutex_lock(&g_s.lock);
    bool accepted = g_s.auth_ticket == ticket;
    if (accepted) {
        request_id = g_s.auth_request_id;
        req = g_s.auth_req;
        if (g_s.have_hello && g_s.client_fd >= 0 && g_s.client_fd == g_s.auth_client_fd) {
            fd = g_s.client_fd;
            generation = g_s.client_generation;
        }
        g_s.auth_ticket = 0;
        g_s.auth_request_id = 0;
        g_s.auth_client_fd = -1;
        memset(&g_s.auth_req, 0, sizeof(g_s.auth_req));
    }
    pthread_mutex_unlock(&g_s.lock);
    if (fd >= 0) {
        uint32_t final_status = status <= ISWS_AUTH_STATUS_ERROR ? status : ISWS_AUTH_STATUS_ERROR;
        const char *final_url = NULL;
        if (final_status == ISWS_AUTH_STATUS_OK) {
            if (callback_url &&
                isws_auth_url_matches_callback(&req, callback_url, strlen(callback_url))) {
                final_url = callback_url;
            } else {
                final_status = ISWS_AUTH_STATUS_ERROR;
                final_url = NULL;
            }
        }
        send_auth_done(fd, generation, request_id, final_status, final_url);
    }
    return accepted;
}

bool meb_client_live(int fd) {
    if (fd < 0 || !atomic_load(&g_s.running)) return false;
    pthread_mutex_lock(&g_s.lock);
    bool live = g_s.have_hello && g_s.client_fd == fd;
    pthread_mutex_unlock(&g_s.lock);
    return live;
}

int meb_send(int fd, uint16_t type, const uint8_t *payload, uint32_t len) {
    return send_msg_if_client(fd, type, payload, len);
}

static void select_app(isws_app_t app) {
    pthread_mutex_lock(&g_s.lock);
    bool change = launcher_idle_locked() && app != g_s.selected_app && isws_app_name(app);
    if (change) {
        g_s.selected_app = app;
        ++g_s.storage_generation;
        g_s.sysinfo.storage_app = ISWS_APP_COUNT;
    }
    pthread_mutex_unlock(&g_s.lock);
    if (change) {
        request_sysinfo_refresh();
        publish_state();
    }
}

bool presenter_launch(isws_app_t app, const isws_launch_opts_t *opts) {
    if (!isws_app_name(app) || !isws_launch_opts_valid(opts) || !atomic_load(&g_s.running)) return false;
    retry_failed_listeners();
    pthread_mutex_lock(&g_s.lock);
    if (!atomic_load(&g_s.running) || !launcher_idle_locked()) {
        pthread_mutex_unlock(&g_s.lock);
        return false;
    }
    struct stat identity;
    if (pipe2(g_s.launch_pipe, O_CLOEXEC) != 0) {
        pthread_mutex_unlock(&g_s.lock);
        return false;
    }
    if (fstat(g_s.launch_pipe[1], &identity)) {
        close(g_s.launch_pipe[0]);
        close(g_s.launch_pipe[1]);
        pthread_mutex_unlock(&g_s.lock);
        return false;
    }
    snprintf(g_s.launch_gate, sizeof(g_s.launch_gate),
             "[ \"$(readlink /proc/%d/fd/%d)\" = 'pipe:[%llu]' ] || exit 143; ",
             (int)getpid(), g_s.launch_pipe[1], (unsigned long long)identity.st_ino);
    g_s.launch_start_ns = now_ns();
    g_s.launch_start_epoch = time(NULL);
    g_s.launch_failure[0] = '\0';
    g_s.launching = true;
    if (g_s.selected_app != app) {
        g_s.selected_app = app;
        ++g_s.storage_generation;
        g_s.sysinfo.storage_app = ISWS_APP_COUNT;
    }
    g_s.launch_opts = *opts;
    g_s.launched_app = app;
    g_s.have_launch_opts = true;
    snprintf(g_s.status_msg, sizeof(g_s.status_msg), "Starting %s via su...", isws_app_name(app));
    pthread_mutex_unlock(&g_s.lock);
    publish_state();

    pthread_t th;
    if (pthread_create(&th, NULL, launch_thread, (void *)(intptr_t)app) != 0) {
        pthread_mutex_lock(&g_s.lock);
        close(g_s.launch_pipe[0]);
        if (g_s.launch_pipe[1] >= 0) close(g_s.launch_pipe[1]);
        g_s.launching = false;
        g_s.launch_stop_requested = false;
        g_s.launched_app = ISWS_APP_COUNT;
        snprintf(g_s.status_msg, sizeof(g_s.status_msg), "pthread_create failed");
        pthread_mutex_unlock(&g_s.lock);
        publish_state();
        return false;
    }
    pthread_detach(th);
    presenter_probe_launch();
    return true;
}

/* The helper SIGKILLs what TERM did not end. A task in uninterruptible
 * sleep dies once its I/O returns: check once more before reporting. */
enum { STOP_RETRY_US = 400000 };

static void *stop_thread(void *arg) {
    (void)arg;
    char err[128] = {0};
    int rc = isws_stop_loader(err, sizeof(err));
    LOGI("stop loader rc=%d selinux=%s", rc, err);
    if (rc != 0) {
        pthread_mutex_lock(&g_s.lock);
        snprintf(g_s.status_msg, sizeof(g_s.status_msg), "Stopping: waiting for the session to exit...");
        pthread_mutex_unlock(&g_s.lock);
        publish_state();
        usleep(STOP_RETRY_US);
        memset(err, 0, sizeof(err));
        rc = isws_stop_loader(err, sizeof(err));
        LOGI("stop loader retry rc=%d selinux=%s", rc, err);
    }

    pthread_mutex_lock(&g_s.lock);
    g_s.stopping = false;
    if (rc == 0) {
        /* Every pinned session process exited: do not wait for the next
         * probe to make Launch available again. */
        ++g_s.process_generation;
        g_s.sysinfo.loader_running = g_s.sysinfo.launch_sh_running = g_s.sysinfo.trustd_running = false;
        g_s.sysinfo.metal_helper_running = g_s.sysinfo.av_helper_running = false;
        g_s.sysinfo.loader_pid = g_s.sysinfo.launch_sh_pid = g_s.sysinfo.trustd_pid = 0;
        snprintf(g_s.status_msg, sizeof(g_s.status_msg),
                 "Stopped; SELinux=%.110s", err[0] ? err : "Enforcing");
    } else {
        g_s.launch_stop_requested = false;
        snprintf(g_s.status_msg, sizeof(g_s.status_msg), "Session cleanup failed: %.96s", err[0] ? err : "no response from su");
    }
    pthread_mutex_unlock(&g_s.lock);

    request_sysinfo_refresh();
    publish_state();
    return NULL;
}

static bool start_stop_async(bool force) {
    pthread_mutex_lock(&g_s.lock);
    if (g_s.stopping) {
        /* Idempotent: a second tap joins the cleanup already running. */
        pthread_mutex_unlock(&g_s.lock);
        return true;
    }
    if (!force && guest_stopped_locked()) {
        pthread_mutex_unlock(&g_s.lock);
        return false;
    }
    g_s.stopping = true;
    g_s.launch_stop_requested = g_s.launching;
    if (g_s.launching && g_s.launch_pipe[1] >= 0) {
        close(g_s.launch_pipe[1]);
        g_s.launch_pipe[1] = -1;
    }
    snprintf(g_s.status_msg, sizeof(g_s.status_msg), "Stopping...");
    pthread_mutex_unlock(&g_s.lock);
    publish_state();

    pthread_t th;
    if (pthread_create(&th, NULL, stop_thread, NULL) != 0) {
        pthread_mutex_lock(&g_s.lock);
        g_s.stopping = false;
        g_s.launch_stop_requested = false;
        snprintf(g_s.status_msg, sizeof(g_s.status_msg), "pthread_create failed");
        pthread_mutex_unlock(&g_s.lock);
        publish_state();
        return false;
    }
    pthread_detach(th);
    return true;
}

static void *purge_thread(void *arg) {
    isws_app_t app = (isws_app_t)(intptr_t)arg;
    int64_t freed_kb = -1;
    int rc = isws_purge_app_cache(app, &freed_kb);
    LOGI("purge %s caches rc=%d freed_kb=%" PRId64, isws_app_name(app), rc, freed_kb);
    char amount[32];
    isws_fmt_kb(freed_kb, amount, sizeof(amount));
    pthread_mutex_lock(&g_s.lock);
    g_s.purging = false;
    ++g_s.storage_generation;
    g_s.sysinfo.storage_app = ISWS_APP_COUNT;
    g_s.storage_pending |= 1u << app;
    if (rc == 0)
        snprintf(g_s.status_msg, sizeof(g_s.status_msg), "Cleared %s of %s caches", amount, isws_app_name(app));
    else
        snprintf(g_s.status_msg, sizeof(g_s.status_msg), "Could not clear all %s caches", isws_app_name(app));
    pthread_mutex_unlock(&g_s.lock);
    request_sysinfo_refresh();
    publish_state();
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Launcher commands (Java UI thread)                                  */
/* ------------------------------------------------------------------ */

bool presenter_select_app(isws_app_t app) {
    if (!isws_app_name(app)) return false;
    select_app(app);
    pthread_mutex_lock(&g_s.lock);
    bool selected = g_s.selected_app == app;
    pthread_mutex_unlock(&g_s.lock);
    return selected;
}

bool presenter_stop(bool force) {
    return atomic_load(&g_s.running) && start_stop_async(force);
}

void presenter_probe_launch(void) {
    pthread_mutex_lock(&g_s.lock);
    g_s.live_probe_requested = true;
    pthread_cond_signal(&g_s.probe_cond);
    pthread_mutex_unlock(&g_s.lock);
}

void presenter_refresh(uint32_t storage_mask) {
    retry_failed_listeners();
    pthread_mutex_lock(&g_s.lock);
    g_s.storage_pending |= storage_mask & ((1u << ISWS_APP_COUNT) - 1u);
    if (!g_s.have_hello) snprintf(g_s.status_msg, sizeof(g_s.status_msg), "Refreshing...");
    pthread_mutex_unlock(&g_s.lock);
    request_sysinfo_refresh();
    publish_state();
}

bool presenter_purge_cache(isws_app_t app) {
    if (!isws_app_name(app) || !atomic_load(&g_s.running)) return false;
    pthread_mutex_lock(&g_s.lock);
    bool ok = launcher_idle_locked() && g_s.sysinfo.probed && g_s.sysinfo.root_available;
    if (ok) {
        g_s.purging = true;
        snprintf(g_s.status_msg, sizeof(g_s.status_msg), "Clearing %s caches...", isws_app_name(app));
    }
    pthread_mutex_unlock(&g_s.lock);
    if (!ok) return false;
    pthread_t th;
    if (pthread_create(&th, NULL, purge_thread, (void *)(intptr_t)app) != 0) {
        pthread_mutex_lock(&g_s.lock);
        g_s.purging = false;
        snprintf(g_s.status_msg, sizeof(g_s.status_msg), "pthread_create failed");
        pthread_mutex_unlock(&g_s.lock);
        publish_state();
        return false;
    }
    pthread_detach(th);
    publish_state();
    return true;
}

void presenter_set_listener(void (*listener)(void)) {
    atomic_store(&g_listener, listener);
}

/* Read one message header + payload. For HELLO the memfd arrives as
 * ancillary data on the same recvmsg. Returns 0 ok, -1 disconnect/error.
 * On success *fd_out is the passed fd or -1. */
static int read_message(int fd, uint16_t *type, uint16_t *flags,
                        uint8_t *payload, uint32_t *paylen, int *fd_out) {
    *fd_out = -1;
    /* Header: plain recv is fine; only HELLO carries an fd, and the fd
     * travels with the first bytes of its message, so use recvmsg for
     * the header as well and keep any ancillary data. */
    uint8_t hdr[ISWS_HEADER_SIZE];
    struct iovec iov = { .iov_base = hdr, .iov_len = sizeof(hdr) };
    uint8_t cbuf[CMSG_SPACE(sizeof(int))];
    struct msghdr mh;
    memset(&mh, 0, sizeof(mh));
    mh.msg_iov = &iov;
    mh.msg_iovlen = 1;
    mh.msg_control = cbuf;
    mh.msg_controllen = sizeof(cbuf);
    size_t got = 0;
    int passed_fd = -1;
    while (got < sizeof(hdr)) {
        iov.iov_base = hdr + got;
        iov.iov_len = sizeof(hdr) - got;
        mh.msg_controllen = sizeof(cbuf);
        ssize_t n = recvmsg(fd, &mh, MSG_CMSG_CLOEXEC);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (passed_fd >= 0) close(passed_fd);
            return -1;
        }
        if (n == 0) {
            if (passed_fd >= 0) close(passed_fd);
            return -1;
        }
        for (struct cmsghdr *c = CMSG_FIRSTHDR(&mh); c; c = CMSG_NXTHDR(&mh, c)) {
            if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS) {
                size_t num = (c->cmsg_len >= sizeof(struct cmsghdr))
                             ? (c->cmsg_len - sizeof(struct cmsghdr)) / sizeof(int)
                             : 0;
                const int *fds = (const int *)CMSG_DATA(c);
                for (size_t fi = 0; fi < num; fi++) {
                    if (passed_fd >= 0) close(passed_fd);
                    passed_fd = fds[fi];
                }
            }
        }
        got += (size_t)n;
        /* Ancillary data only arrives with the first recvmsg chunk in
         * practice; a header split across recvs still works because we
         * keep looping, but the fd is only attached to the first chunk. */
        if (got >= sizeof(hdr)) break;
    }
    uint32_t len = 0;
    if (isws_decode_header(hdr, sizeof(hdr), type, flags, &len) != 0) {
        if (passed_fd >= 0) close(passed_fd);
        return -1;
    }
    if (len > ISWS_MAX_PAYLOAD) {
        if (passed_fd >= 0) close(passed_fd);
        return -1;
    }
    if (len > 0 && read_exact(fd, payload, len) != 0) {
        if (passed_fd >= 0) close(passed_fd);
        return -1;
    }
    *paylen = len;
    *fd_out = passed_fd;
    return 0;
}

static void send_frame_done(int fd, uint64_t frame_id, uint32_t status) {
    int64_t vsync;
    pthread_mutex_lock(&g_s.lock);
    vsync = g_s.last_vsync_ns ? g_s.last_vsync_ns : now_ns();
    pthread_mutex_unlock(&g_s.lock);
    isws_frame_done_t d = { .frame_id = frame_id, .vsync_ns = vsync,
                            .status = status, .reserved = 0 };
    uint8_t buf[ISWS_FRAME_DONE_PAYLOAD_SIZE];
    size_t n = isws_encode_frame_done(buf, sizeof(buf), &d);
    send_msg(fd, ISWS_MSG_FRAME_DONE, buf, (uint32_t)n);
}

static void *client_thread(void *arg) {
    int fd = (int)(intptr_t)arg;
    uint8_t payload[ISWS_MAX_PAYLOAD];
    bool hello_done = false;

    while (atomic_load(&g_s.running)) {
        uint16_t type = 0, flags = 0;
        uint32_t len = 0;
        int passed_fd = -1;
        if (read_message(fd, &type, &flags, payload, &len, &passed_fd) != 0) {
            if (passed_fd >= 0) close(passed_fd);
            break;
        }
        /* Any fd on a non-HELLO message is a protocol error; close it and disconnect. */
        if (type != ISWS_MSG_HELLO && passed_fd >= 0) {
            close(passed_fd);
            send_error(fd, ISWS_ERR_BAD_MESSAGE, "unexpected fd on non-HELLO message");
            break;
        }

        if (type == ISWS_MSG_HELLO) {
            if (hello_done) {
                if (passed_fd >= 0) close(passed_fd);
                send_error(fd, ISWS_ERR_BAD_MESSAGE, "duplicate HELLO");
                break;
            }
            isws_hello_t h;
            if (isws_decode_hello(payload, len, &h) != 0) {
                send_error(fd, ISWS_ERR_BAD_HELLO, "malformed HELLO payload");
                if (passed_fd >= 0) close(passed_fd);
                break;
            }
            uint32_t err = isws_validate_hello(&h);
            if (err != ISWS_ERR_NONE) {
                send_error(fd, err, "HELLO rejected");
                if (passed_fd >= 0) close(passed_fd);
                break;
            }
            if (passed_fd < 0) {
                send_error(fd, ISWS_ERR_NO_FD, "HELLO without memfd");
                break;
            }
            uint64_t need = isws_memfd_size(&h);
            struct stat st;
            if (need == 0 || fstat(passed_fd, &st) != 0 || !S_ISREG(st.st_mode) ||
                st.st_size < 0 || (uint64_t)st.st_size < need) {
                send_error(fd, ISWS_ERR_BAD_HELLO, "memfd too small or invalid");
                close(passed_fd);
                break;
            }
            uint8_t *mem = (uint8_t *)mmap(NULL, (size_t)need, PROT_READ,
                                           MAP_SHARED, passed_fd, 0);
            if (mem == MAP_FAILED) {
                send_error(fd, ISWS_ERR_INTERNAL, "mmap memfd failed");
                close(passed_fd);
                break;
            }
            bool send_info = false;
            isws_info_t info_snap;
            int64_t tnow = now_ns();
            pthread_mutex_lock(&g_s.lock);
            if (g_s.client_fd != fd) { /* replaced while validating HELLO */
                pthread_mutex_unlock(&g_s.lock);
                munmap(mem, (size_t)need);
                close(passed_fd);
                break;
            }
            g_s.have_hello = true;
            g_s.hello = h;
            g_s.memfd = passed_fd;
            g_s.mem = mem;
            g_s.mem_size = (size_t)need;
            g_s.have_last_frame = false;
            g_s.frames_presented = 0;
            g_s.frames_dropped = 0;
            g_s.bytes_copied = 0;
            g_s.touches_sent = 0;
            g_s.haptics_performed = 0;
            g_s.haptics_skipped = 0;
            g_s.status_bar_updates = 0;
            g_s.session_start_ns = tnow;
            g_s.fps_win_start_ns = tnow;
            g_s.fps_win_frames = 0;
            g_s.current_fps = 0.0;
            g_s.status_msg[0] = '\0';
            refresh_mapping_locked(&send_info, &info_snap);
            pthread_mutex_unlock(&g_s.lock);
            hello_done = true;
            LOGI("client connected: %ux%u stride=%u memfd=%zu bytes",
                 h.width, h.height, h.stride, (size_t)need);
            isws_ready_t r = {
                .version = ISWS_VERSION,
                .flags = SERVER_READY_FLAGS,
                .max_in_flight = ISWS_MAX_IN_FLIGHT
            };
            /* Queue the initial INFO with READY so that waking the guest on
             * READY doesn't race a separate send of an already known mapping.
             * Legacy clients still receive the same two framed messages. */
            uint8_t reply[2 * ISWS_HEADER_SIZE + ISWS_READY_PAYLOAD_SIZE + ISWS_INFO_PAYLOAD_SIZE];
            size_t n = isws_encode_ready(reply + ISWS_HEADER_SIZE, ISWS_READY_PAYLOAD_SIZE, &r);
            isws_encode_header(reply, ISWS_MSG_READY, 0, (uint32_t)n);
            n += ISWS_HEADER_SIZE;
            if (send_info) {
                size_t len = isws_encode_info(reply + n + ISWS_HEADER_SIZE, ISWS_INFO_PAYLOAD_SIZE, &info_snap);
                isws_encode_header(reply + n, ISWS_MSG_INFO, 0, (uint32_t)len);
                n += ISWS_HEADER_SIZE + len;
            }
            pthread_mutex_lock(&g_s.send_lock);
            int sent = send_all(fd, reply, n);
            pthread_mutex_unlock(&g_s.send_lock);
            if (sent != 0) break;
            log_current_mapping("hello");
            publish_state();
            continue;
        }

        if (!hello_done) {
            send_error(fd, ISWS_ERR_BAD_MESSAGE, "first message must be HELLO");
            break;
        }

        if (type == ISWS_MSG_SUBSCRIBE_VISIBILITY) {
            pthread_mutex_lock(&g_s.send_lock);
            if (g_s.client_fd != fd) {
                pthread_mutex_unlock(&g_s.send_lock);
                break;
            }
            bool valid = isws_subscribe_visibility(&g_s.visibility_peer, SERVER_READY_FLAGS, flags, len) == 0;
            bool sent = valid && isws_flush_visibility_locked(fd, &g_s.visibility_peer, &g_s.visibility) == 0;
            pthread_mutex_unlock(&g_s.send_lock);
            if (!valid)
                send_error(fd, ISWS_ERR_BAD_MESSAGE, "invalid visibility subscription");
            if (!sent) break;
            continue;
        }

        if (type == ISWS_MSG_PRESENT) {
            isws_present_t p;
            if (isws_decode_present(payload, len, &p) != 0) {
                send_error(fd, ISWS_ERR_BAD_PRESENT, "malformed PRESENT");
                break;
            }
            if (p.buffer_index >= ISWS_NUM_BUFFERS) {
                send_error(fd, ISWS_ERR_BAD_PRESENT, "buffer index out of range");
                break;
            }
            bool dropped = false;
            pthread_mutex_lock(&g_s.lock);
            if (g_s.in_flight[p.buffer_index]) dropped = true;
            else g_s.in_flight[p.buffer_index] = true;
            pthread_mutex_unlock(&g_s.lock);
            if (dropped) {
                /* Policy (see PROTOCOL.md): never block the client and
                 * never present a buffer twice; ack it as dropped so the
                 * client can reuse the buffer immediately. */
                pthread_mutex_lock(&g_s.lock);
                g_s.frames_dropped++;
                pthread_mutex_unlock(&g_s.lock);
                send_frame_done(fd, p.frame_id, 1);
                continue;
            }
            uint64_t bytes = 0;
            int rc = present_frame(&p, &bytes);
            pthread_mutex_lock(&g_s.lock);
            g_s.in_flight[p.buffer_index] = false;
            int64_t now = now_ns();
            bool first_frame = false;
            if (rc == 0) {
                first_frame = g_s.frames_presented++ == 0;
                g_s.bytes_copied += bytes;
                g_s.fps_win_frames++;
                int64_t dt = now - g_s.fps_win_start_ns;
                if (dt >= 500000000LL) {
                    g_s.current_fps = (double)g_s.fps_win_frames * 1e9 / (double)dt;
                    g_s.fps_win_start_ns = now;
                    g_s.fps_win_frames = 0;
                }
            } else {
                g_s.frames_dropped++;
            }
            if (now - g_s.stats_last_log_ns >= 1000000000LL) {
                g_s.stats_last_log_ns = now;
                LOGI("stats: presented=%" PRIu64 " dropped=%" PRIu64
                     " copied=%" PRIu64 " bytes",
                     g_s.frames_presented, g_s.frames_dropped, g_s.bytes_copied);
            }
            pthread_mutex_unlock(&g_s.lock);
            /* The viewer drops its waiting card now, not on its next status poll. */
            if (first_frame) publish_state();
            /* Ack even when there was no window yet: the frame is gone,
             * the client must be free to reuse the buffer. */
            send_frame_done(fd, p.frame_id, rc == 0 ? 0 : 1);
            continue;
        }

        if (type == ISWS_MSG_KEYBOARD) {
            isws_keyboard_req_t req;
            if (isws_decode_keyboard_req(payload, len, &req) != 0) {
                send_error(fd, ISWS_ERR_BAD_MESSAGE, "bad KEYBOARD payload");
                break;
            }
            if (req.show) ime_show();
            else ime_hide();
            continue;
        }

        if (type == ISWS_MSG_STATUS_BAR) {
            isws_status_bar_t sb;
            if (isws_decode_status_bar(payload, len, &sb) != 0) {
                send_error(fd, ISWS_ERR_BAD_MESSAGE, "bad STATUS_BAR payload");
                break;
            }
            pthread_mutex_lock(&g_s.lock);
            bool changed = g_s.client_fd == fd &&
                           (g_s.status_bar_style != sb.style || g_s.status_bar_flags != sb.flags);
            if (changed) {
                g_s.status_bar_style = sb.style;
                g_s.status_bar_flags = sb.flags;
                g_s.status_bar_updates++;
            }
            pthread_mutex_unlock(&g_s.lock);
            if (changed) {
                LOGI("guest status bar: %s%s", sb.style == ISWS_STATUS_BAR_LIGHT_CONTENT ? "light" : "dark",
                     sb.flags & ISWS_STATUS_BAR_FLAG_HIDDEN ? " hidden" : "");
                publish_state();
            }
            continue;
        }

        if (type == ISWS_MSG_HAPTIC) {
            isws_haptic_t h;
            if (isws_decode_haptic(payload, len, &h) != 0) {
                send_error(fd, ISWS_ERR_BAD_MESSAGE, "bad HAPTIC payload");
                break;
            }
            bool ok = perform_haptic_feedback(&h);
            pthread_mutex_lock(&g_s.lock);
            if (ok) g_s.haptics_performed++;
            else g_s.haptics_skipped++;
            pthread_mutex_unlock(&g_s.lock);
            continue;
        }

        if (type == ISWS_MSG_DOCPICKER_REQ) {
            static int64_t next_guest_ticket;
            isws_docpicker_req_t req;
            if (isws_decode_docpicker_req(payload, len, &req) != 0) {
                send_error(fd, ISWS_ERR_BAD_MESSAGE, "bad DOCPICKER_REQ payload");
                break;
            }
            if (req.mode == ISWS_DOCPICKER_MODE_OPEN) {
                /* Open-in-place/bookmark semantics cannot be fulfilled honestly
                 * by a copy-only Android SAF import. */
                send_docpicker_reply(fd, req.request_id, ISWS_DOCPICKER_STATUS_UNSUPPORTED, 0, NULL, NULL);
                continue;
            }
            int64_t ticket = 0;
            isws_app_t app = ISWS_APP_COUNT;
            ANativeActivity *activity = NULL;
            pthread_mutex_lock(&g_s.lock);
            if (atomic_load(&g_s.running) && g_s.client_fd == fd &&
                g_s.import_ticket == 0 && g_s.guest_pick_ticket == 0 &&
                g_s.safari_ticket == 0 && g_s.auth_ticket == 0 && !meb_busy() &&
                g_s.app && g_s.app->activity) {
                app = resolve_guest_app_locked();
                if (app < ISWS_APP_COUNT) {
                    ticket = g_s.guest_pick_ticket = ++next_guest_ticket;
                    g_s.guest_pick_request_id = req.request_id;
                    g_s.guest_pick_client_fd = fd;
                    g_s.guest_pick_app = app;
                    activity = g_s.app->activity;
                }
            }
            pthread_mutex_unlock(&g_s.lock);
            if (!ticket) {
                send_docpicker_reply(fd, req.request_id, ISWS_DOCPICKER_STATUS_ERROR, 0, NULL, NULL);
                continue;
            }
            if (!document_picker_open_guest(activity, ticket, app, req.request_id,
                                            req.mime_len ? req.mime : "*/*")) {
                document_guest_import_finish(ticket, ISWS_DOCPICKER_STATUS_ERROR,
                                             NULL, NULL, "Android file picker unavailable");
            }
            continue;
        }

        if (type == ISWS_MSG_SAFARI_OPEN) {
            static int64_t next_safari_ticket;
            isws_safari_open_t req;
            if (flags != 0 || isws_decode_safari_open(payload, len, &req) != 0) {
                send_error(fd, ISWS_ERR_BAD_MESSAGE, "bad SAFARI_OPEN payload");
                break;
            }
            int64_t ticket = 0;
            ANativeActivity *activity = NULL;
            pthread_mutex_lock(&g_s.lock);
            if (atomic_load(&g_s.running) && g_s.client_fd == fd &&
                g_s.import_ticket == 0 && g_s.guest_pick_ticket == 0 &&
                g_s.safari_ticket == 0 && g_s.auth_ticket == 0 && !meb_busy() &&
                g_s.app && g_s.app->activity) {
                ticket = g_s.safari_ticket = ++next_safari_ticket;
                g_s.safari_request_id = req.request_id;
                g_s.safari_client_fd = fd;
                activity = g_s.app->activity;
            }
            pthread_mutex_unlock(&g_s.lock);
            if (!ticket) {
                send_safari_closed(fd, req.request_id, ISWS_SAFARI_STATUS_ERROR);
                continue;
            }
            LOGI("safari open request_id=%" PRIu64 " url_len=%u",
                 req.request_id, (unsigned)req.url_len);
            if (!safari_bridge_open(activity, ticket, req.request_id, req.url)) {
                safari_bridge_finish(ticket, ISWS_SAFARI_STATUS_UNAVAILABLE);
            }
            continue;
        }

        if (type == ISWS_MSG_AUTH_OPEN) {
            static int64_t next_auth_ticket;
            isws_auth_open_t req;
            if (flags != 0 || isws_decode_auth_open(payload, len, &req) != 0) {
                send_error(fd, ISWS_ERR_BAD_MESSAGE, "bad AUTH_OPEN payload");
                break;
            }
            int64_t ticket = 0;
            uint32_t reject_status = ISWS_AUTH_STATUS_ERROR;
            ANativeActivity *activity = NULL;
            pthread_mutex_lock(&g_s.lock);
            if (atomic_load(&g_s.running) && g_s.client_fd == fd &&
                g_s.app && g_s.app->activity) {
                if (g_s.import_ticket != 0 || g_s.guest_pick_ticket != 0 ||
                    g_s.safari_ticket != 0 || g_s.auth_ticket != 0 || meb_busy()) {
                    reject_status = ISWS_AUTH_STATUS_ERROR;
                } else if (!g_s.resumed || !g_s.viewer_visible) {
                    reject_status = ISWS_AUTH_STATUS_UNAVAILABLE;
                } else {
                    ticket = g_s.auth_ticket = ++next_auth_ticket;
                    g_s.auth_request_id = req.request_id;
                    g_s.auth_client_fd = fd;
                    g_s.auth_req = req;
                    activity = g_s.app->activity;
                }
            } else {
                reject_status = ISWS_AUTH_STATUS_UNAVAILABLE;
            }
            pthread_mutex_unlock(&g_s.lock);
            if (!ticket) {
                /* The request reader owns fd until this rejection returns. */
                send_auth_done(fd, 0, req.request_id, reject_status, NULL);
                continue;
            }
            LOGI("auth open request_id=%" PRIu64 " flags=0x%x cb_type=%u url_len=%u",
                 req.request_id, req.flags, (unsigned)req.callback_type, (unsigned)req.url_len);
            if (!auth_bridge_open(activity, ticket, req.request_id, req.flags,
                                  req.callback_type, req.url, req.callback_a,
                                  req.callback_b_len ? req.callback_b : NULL)) {
                auth_bridge_finish(ticket, ISWS_AUTH_STATUS_UNAVAILABLE, NULL);
            }
            continue;
        }

        if (type == ISWS_MSG_FILE_EXPORT_OPEN || type == ISWS_MSG_SHARE_OPEN ||
            type == ISWS_MSG_PHOTO_PICK_OPEN || type == ISWS_MSG_MEDIA_SAVE) {
            isws_app_t app = ISWS_APP_COUNT;
            ANativeActivity *activity = NULL;
            pthread_mutex_lock(&g_s.lock);
            if (atomic_load(&g_s.running) && g_s.client_fd == fd &&
                g_s.import_ticket == 0 && g_s.guest_pick_ticket == 0 &&
                g_s.safari_ticket == 0 && g_s.auth_ticket == 0 &&
                g_s.app && g_s.app->activity) {
                app = resolve_guest_app_locked();
                if (app < ISWS_APP_COUNT) activity = g_s.app->activity;
            }
            pthread_mutex_unlock(&g_s.lock);
            if (meb_handle(fd, type, flags, payload, len, app, activity) < 0) {
                send_error(fd, ISWS_ERR_BAD_MESSAGE, "bad media bridge payload");
                break;
            }
            continue;
        }

        if (type == ISWS_MSG_GOODBYE) {
            break;
        }

        send_error(fd, ISWS_ERR_BAD_MESSAGE, "unknown message type");
        break;
    }

    pthread_mutex_lock(&g_s.draw_lock);
    pthread_mutex_lock(&g_s.lock);
    bool was_active = (g_s.client_fd == fd);
    if (was_active) reset_session_locked();
    pthread_mutex_unlock(&g_s.lock);
    pthread_mutex_unlock(&g_s.draw_lock);
    close(fd);
    if (was_active) {
        request_sysinfo_refresh();
        clear_window();
        publish_state();
    }
    LOGI("client disconnected");
    return NULL;
}

/* The reader owns and closes its fd. Wake it even if it is still waiting for
 * the rest of HELLO. It must finish using this session before the next one. */
static void join_client(pthread_t thread) {
    pthread_mutex_lock(&g_s.lock);
    if (g_s.client_fd >= 0) shutdown(g_s.client_fd, SHUT_RDWR);
    pthread_mutex_unlock(&g_s.lock);
    pthread_join(thread, NULL);
}

static void *socket_thread(void *arg) {
    int srv = (int)(intptr_t)arg;
    pthread_t reader;
    bool have_reader = false;
    while (atomic_load(&g_s.running)) {
        int fd = accept4(srv, NULL, NULL, SOCK_CLOEXEC);
        if (fd < 0) {
            if (errno == EINTR) continue;
            if (!atomic_load(&g_s.running)) break;
            LOGW("accept failed: %s", strerror(errno));
            continue;
        }
        if (have_reader) {
            join_client(reader);
            have_reader = false;
        }
        /* Accept connections from any uid (including uid shell=2000 from
         * /data/local/tmp/ioswine), while logging peer credentials. */
        struct ucred cred;
        socklen_t cred_len = sizeof(cred);
        int32_t peer_pid = 0;
        if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &cred_len) == 0) {
            peer_pid = (int32_t)cred.pid;
            LOGI("accepted client pid=%d uid=%u gid=%u",
                 (int)cred.pid, (unsigned)cred.uid, (unsigned)cred.gid);
        } else {
            LOGW("getsockopt(SO_PEERCRED) failed: %s", strerror(errno));
        }
        pthread_mutex_lock(&g_s.lock);
        if (!atomic_load(&g_s.running)) {
            pthread_mutex_unlock(&g_s.lock);
            close(fd);
            break;
        }
        set_client_fd_locked(fd);
        if (g_s.import_ticket) g_s.import_interrupted = true;
        g_s.client_pid = peer_pid;
        pthread_mutex_unlock(&g_s.lock);
        if (pthread_create(&reader, NULL, client_thread, (void *)(intptr_t)fd) != 0) {
            LOGE("pthread_create failed");
            pthread_mutex_lock(&g_s.lock);
            if (g_s.client_fd == fd) set_client_fd_locked(-1);
            pthread_mutex_unlock(&g_s.lock);
            close(fd);
            continue;
        }
        have_reader = true;
    }
    if (have_reader) join_client(reader);
    return NULL;
}

static bool start_socket_server(const char *name, pthread_t *thread) {
    pthread_mutex_lock(&g_s.lock);
    int fd = start_abstract_listener(name, SOCK_STREAM, 4, thread, socket_thread, &g_s.listen_status);
    int error = g_s.listen_status.error;
    if (fd < 0) {
        LOGE("@%s %s failed: errno=%d (%s)", name, g_s.listen_status.stage, error, strerror(error));
    } else {
        g_s.listen_fd = fd;
        LOGI("listening on abstract socket @%s", name);
    }
    pthread_mutex_unlock(&g_s.lock);
    if (fd < 0) errno = error;
    return fd >= 0;
}

/* UI Looper only. A replaced Activity or a helper may briefly retain the
 * abstract name. Never disrupt its owner; retry only an occupied address. */
static pthread_t g_socket_worker;
static const uint32_t bind_retry_ms[] = {250, 500, 1000, 2000, 4000, 8000};
enum { BIND_RETRIES = sizeof(bind_retry_ms) / sizeof(bind_retry_ms[0]) };
static struct listener_retry {
    int error;
    unsigned next_delay;
    bool posted;
} bind_retry;

static void delayed_listener_retry(int64_t frame_time, void *epoch);

static void try_listeners(void) {
    int error = 0;
    if (g_s.listen_fd < 0) {
        if (start_socket_server(ISWS_SOCKET_NAME, &g_socket_worker)) {
            bind_retry.next_delay = 0; /* scanout gets its own retry budget */
        } else {
            error = errno;
        }
    }
#ifdef IOSWINE_AHB_SCANOUT
    if (!error) {
        scanout_set_first_frame_listener(publish_state);
        if (scanout_start()) {
            /* A guest and window may already be live after a scanout-only retry. */
            pthread_mutex_lock(&g_s.lock);
            update_scanout_locked();
            pthread_mutex_unlock(&g_s.lock);
        } else {
            error = errno;
        }
    }
#endif
    bind_retry.error = error;
    if (error == EADDRINUSE && !bind_retry.posted && bind_retry.next_delay < BIND_RETRIES) {
        bind_retry.posted = true;
        AChoreographer_postFrameCallbackDelayed64(AChoreographer_getInstance(), delayed_listener_retry,
                (void *)(uintptr_t)g_s.visibility.epoch, bind_retry_ms[bind_retry.next_delay++]);
    }
}

static void delayed_listener_retry(int64_t frame_time, void *epoch) {
    (void)frame_time;
    if (!atomic_load(&g_s.running) || (uintptr_t)epoch != g_s.visibility.epoch) return;
    bind_retry.posted = false;
    if (bind_retry.error == EADDRINUSE) try_listeners();
}

/* A user action can recover sooner, or after the timer budget has expired.
 * One already-posted callback is shared; it does nothing after recovery. */
static void retry_failed_listeners(void) {
    if (!bind_retry.error || !atomic_load(&g_s.running)) return;
    if (!bind_retry.posted) bind_retry.next_delay = 0;
    try_listeners();
}

/* ------------------------------------------------------------------ */
/* Vsync                                                               */
/* ------------------------------------------------------------------ */

static uint64_t next_vsync_gen_locked(void) {
    do {
        ++g_s.vsync_gen;
    } while ((uintptr_t)g_s.vsync_gen == 0);
    return g_s.vsync_gen;
}

static void on_vsync(int64_t frame_time_nanos, void *data) {
    pthread_mutex_lock(&g_s.lock);
    if (!atomic_load(&g_s.running) || !g_s.vsync_running ||
        (uintptr_t)data != (uintptr_t)g_s.vsync_gen) {
        if ((uintptr_t)data == (uintptr_t)g_s.vsync_gen) g_s.vsync_running = false;
        pthread_mutex_unlock(&g_s.lock);
        return;
    }
    g_s.last_vsync_ns = frame_time_nanos;
    pthread_mutex_unlock(&g_s.lock);
    /* 64-bit variant: the old postFrameCallback is deprecated since API 29
     * and its callback type (void(*)(void*)) does not match on_vsync. */
    AChoreographer_postFrameCallback64(AChoreographer_getInstance(), on_vsync, data);
}

/* UI thread. Only a started Activity keeps a frame callback posted. */
static void set_vsync(bool run) {
    uintptr_t gen = 0;
    bool post = false;
    pthread_mutex_lock(&g_s.lock);
    if (atomic_load(&g_s.running)) {
        if (run) {
            if (!g_s.vsync_running) {
                g_s.vsync_running = true;
                gen = (uintptr_t)next_vsync_gen_locked();
                post = true;
            }
        } else if (g_s.vsync_running) {
            g_s.vsync_running = false;
            next_vsync_gen_locked();
        }
    }
    pthread_mutex_unlock(&g_s.lock);
    if (post) AChoreographer_postFrameCallback64(AChoreographer_getInstance(), on_vsync, (void *)gen);
}

/* ------------------------------------------------------------------ */
/* Input                                                               */
/* ------------------------------------------------------------------ */

/* Cancel live guest contacts, e.g. when the launcher covers the guest. */
static void cancel_touches(void) {
    pthread_mutex_lock(&g_s.lock);
    int fd = g_s.have_hello ? g_s.client_fd : -1;
    bool have_map = g_s.mapping_valid;
    isws_info_t map = g_s.mapping;
    uint64_t touch_gen = g_s.touch_session_gen;
    pthread_mutex_unlock(&g_s.lock);
    if (!g_ti_mapper_ready) return;
    sync_touch_mapper_ui(touch_gen);
    if (fd < 0 || !have_map || !ti_mapper_active_count(&g_ti_mapper)) return;
    ti_emit_ctx_t ectx;
    ectx.fd = fd;
    ectx.n = 0;
    ti_mapper_set_map(&g_ti_mapper, &map, ti_send_touch, &ectx);
    ti_motion_t cancel = {.masked_action = TI_ACTION_CANCEL, .timestamp_ns = now_ns()};
    ti_mapper_feed(&g_ti_mapper, &cancel, ti_send_touch, &ectx);
    ti_emit_flush(&ectx);
}

/* Caller holds g_s.lock. Publish STOPPED before closing the presenter peer;
 * on reveal, restore the target and its INFO before waking the guest. */
static void update_viewer_lifecycle_locked(void) {
    bool started = g_s.resumed && g_s.viewer_visible;
    if (started) {
        update_scanout_locked();
        republish_target_locked();
    }
    pthread_mutex_lock(&g_s.send_lock);
    if (isws_set_visibility(&g_s.visibility, started ? ISWS_VISIBILITY_STARTED : ISWS_VISIBILITY_STOPPED) > 0)
        isws_flush_visibility_locked(g_s.client_fd, &g_s.visibility_peer, &g_s.visibility);
    pthread_mutex_unlock(&g_s.send_lock);
    if (!started) update_scanout_locked();
}

/* The guest sees focus only while its view is the visible, focused one. */
void presenter_set_viewer_visible(bool visible) {
    pthread_mutex_lock(&g_s.lock);
    bool changed = g_s.viewer_visible != visible;
    g_s.viewer_visible = visible;
    if (changed) update_viewer_lifecycle_locked();
    int fd = g_s.have_hello ? g_s.client_fd : -1;
    bool focused = g_s.focused;
    pthread_mutex_unlock(&g_s.lock);
    if (!changed) return;
    LOGI("guest view %s", visible ? "revealed" : "covered");
    if (!visible) cancel_touches();
    if (fd >= 0 && focused) send_focus(fd, visible ? 1u : 0u);
    if (visible) redraw_last_frame();
    publish_state();
}

bool presenter_key(int32_t key, int32_t action, int32_t rep) {
    int64_t ts = now_ns();
    pthread_mutex_lock(&g_s.lock);
    int fd = g_s.have_hello && g_s.viewer_visible ? g_s.client_fd : -1;
    pthread_mutex_unlock(&g_s.lock);
    if (fd < 0) return false;

    if (key == AKEYCODE_BACK) {
        if (action == AKEY_EVENT_ACTION_DOWN) {
            if (rep == 0) {
                g_s.back_down_ns = ts;
                g_s.back_long_triggered = false;
                send_key(fd, ISWS_KEY_BACK, ISWS_KEY_ACTION_DOWN, ts);
            } else if (!g_s.back_long_triggered && g_s.back_down_ns > 0 &&
                       (ts - g_s.back_down_ns) >= 700000000LL) {
                g_s.back_long_triggered = true;
                send_key(fd, ISWS_KEY_BACK, ISWS_KEY_ACTION_UP, ts);
                start_stop_async(false);
            }
        } else if (action == AKEY_EVENT_ACTION_UP) {
            if (!g_s.back_long_triggered && g_s.back_down_ns > 0 &&
                (ts - g_s.back_down_ns) >= 700000000LL) {
                g_s.back_long_triggered = true;
                start_stop_async(false);
            }
            g_s.back_down_ns = 0;
            send_key(fd, ISWS_KEY_BACK, ISWS_KEY_ACTION_UP, ts);
        }
        return true; /* consumed: the client decides what back means */
    }
    /* Hardware keys the keyboard skeleton consumes (019 lane 06):
     * DEL, ENTER, TAB and the DPAD arrows are forwarded as KEY
     * events with their Android keycode; the client maps them to
     * deleteBackward / newline / tab / cursor moves. Printable
     * keys from a hardware keyboard still arrive here as KEY
     * events too, but the client ignores unknown keycodes: a
     * hardware keyboard that should type text needs the
     * InputConnection follow-up, same as the soft keyboard.
     * Volume keys stay with Android. */
    if (key == AKEYCODE_DEL || key == AKEYCODE_ENTER ||
        key == AKEYCODE_TAB || key == AKEYCODE_DPAD_LEFT ||
        key == AKEYCODE_DPAD_RIGHT || key == AKEYCODE_DPAD_UP ||
        key == AKEYCODE_DPAD_DOWN || key == AKEYCODE_ESCAPE) {
        send_key(fd, (uint32_t)key,
                 action == AKEY_EVENT_ACTION_DOWN
                     ? ISWS_KEY_ACTION_DOWN : ISWS_KEY_ACTION_UP,
                 ts);
        return true;
    }
    return false;
}

/* The JNI layer fills pointers, pointer_count and history in view pixels,
 * which are exactly the guest SurfaceView's window pixels. */
bool presenter_motion(int32_t action, const ti_motion_t *raw) {
    if (!raw) return false;
    pthread_mutex_lock(&g_s.lock);
    int fd = g_s.have_hello && g_s.viewer_visible ? g_s.client_fd : -1;
    bool have_map = g_s.mapping_valid;
    isws_info_t map = g_s.mapping;
    uint64_t touch_gen = g_s.touch_session_gen;
    pthread_mutex_unlock(&g_s.lock);
    int32_t masked = action & AMOTION_EVENT_ACTION_MASK;
    if (masked == AMOTION_EVENT_ACTION_DOWN || masked == AMOTION_EVENT_ACTION_UP)
        LOGI("touch %s map=%d fd=%d", masked == AMOTION_EVENT_ACTION_DOWN ? "down" : "up",
             (int)have_map, fd);
    if (fd < 0 || !have_map) {
        if (g_ti_mapper_ready && g_ti_local_gen != touch_gen)
            sync_touch_mapper_ui(touch_gen);
        return false;
    }

    sync_touch_mapper_ui(touch_gen);
    /* A mapping change under live contacts cancels them first
     * (the mapper emits the CANCELs through the same callback). */
    ti_emit_ctx_t ectx;
    ectx.fd = fd;
    ectx.n = 0;
    ti_mapper_set_map(&g_ti_mapper, &map, ti_send_touch, &ectx);

    ti_motion_t motion = *raw;
    switch (masked) {
        case AMOTION_EVENT_ACTION_DOWN:
        case AMOTION_EVENT_ACTION_POINTER_DOWN:
            motion.masked_action = TI_ACTION_DOWN; break;
        case AMOTION_EVENT_ACTION_MOVE:
            motion.masked_action = TI_ACTION_MOVE; break;
        case AMOTION_EVENT_ACTION_UP:
        case AMOTION_EVENT_ACTION_POINTER_UP:
            motion.masked_action = TI_ACTION_UP; break;
        case AMOTION_EVENT_ACTION_CANCEL:
            motion.masked_action = TI_ACTION_CANCEL; break;
        default:
            motion.masked_action = TI_ACTION_OTHER; break;
    }
    motion.pointer_index = (uint32_t)((action & AMOTION_EVENT_ACTION_POINTER_INDEX_MASK) >>
                                      AMOTION_EVENT_ACTION_POINTER_INDEX_SHIFT);
    if (motion.pointer_count > ISWS_MAX_POINTERS) motion.pointer_count = ISWS_MAX_POINTERS;
    /* Historical samples, oldest first. The mapper emits them before the
     * current sample (F5). */
    if (motion.masked_action != TI_ACTION_MOVE) motion.history_count = 0;
    if (motion.history_count > TI_MAX_HISTORY) motion.history_count = TI_MAX_HISTORY;
    /* Preserve the sample time: queued Android DOWN/UP callbacks may run
     * back-to-back even though the finger was held long enough for a press. */
    ti_mapper_feed(&g_ti_mapper, &motion, ti_send_touch, &ectx);
    ti_emit_flush(&ectx);
    return true;
}

/* ------------------------------------------------------------------ */
/* Lifecycle                                                           */
/* ------------------------------------------------------------------ */

static uint32_t rotation_from_config(AConfiguration *config) {
    int32_t o = config ? AConfiguration_getOrientation(config) : ACONFIGURATION_ORIENTATION_PORT;
    /* AConfiguration only exposes portrait/landscape/square, not the
     * exact rotation. We report 0 for portrait and 90 for landscape;
     * the exact degrees are not needed: INFO carries the window size
     * and mapping, which is what touch mapping depends on. */
    return o == ACONFIGURATION_ORIENTATION_LAND ? 90u : 0u;
}

static void update_window_insets_locked(struct isws_host *app, bool new_content_rect) {
    int32_t density = app->config ? AConfiguration_getDensity(app->config) : 0;
    /* A host that measured every inset already placed the window clear of
     * the gesture area; otherwise keep the portrait 32dp fallback. */
    g_s.gesture_px = !app->insets_exact && density > 0 && density < 1000 ? (32 * density + 159) / 160 : 0;
    /* The Activity writes contentRect under app->mutex. */
    pthread_mutex_lock(&app->mutex);
    ARect r = app->contentRect;
    g_s.edge_to_edge = app->edge_to_edge;
    g_s.bars_top = app->bars_top > 0 ? app->bars_top : 0;
    g_s.bars_bottom = app->bars_bottom > 0 ? app->bars_bottom : 0;
    pthread_mutex_unlock(&app->mutex);

    if (new_content_rect || memcmp(&r, &g_s.content_rect, sizeof(r)) != 0) {
        g_s.content_rect = (ARect){0};
        g_s.content_w = g_s.content_h = 0;
        if (r.left >= 0 && r.left < r.right && r.right <= g_s.window_w &&
            r.top >= 0 && r.top < r.bottom && r.bottom <= g_s.window_h) {
            g_s.content_rect = r;
            g_s.content_w = g_s.window_w;
            g_s.content_h = g_s.window_h;
        }
    }
}

/* Shared window-size refresh for CONFIG_CHANGED and WINDOW_RESIZED
 * (020: WINDOW_RESIZED was unhandled, so a post-creation resize
 * never updated the mapping; 021: the launcher's CONFIG_CHANGED
 * case duplicated this body inline, so the helper was dead code).
 * Re-reads the window size, refreshes
 * the mapping, sends INFO if it changed, and logs the new mapping.
 * Does NOT redraw: the caller decides blank window vs last
 * frame (see redraw_after_resize). */
static void on_window_size_changed(struct isws_host *app,
                                   const char *tag, bool new_content_rect) {
    bool send_info = false;
    isws_info_t info_snap;
    int client_fd = -1;
    pthread_mutex_lock(&g_s.draw_lock);
    pthread_mutex_lock(&g_s.lock);
    if (g_s.window) {
        g_s.window_w = ANativeWindow_getWidth(g_s.window);
        g_s.window_h = ANativeWindow_getHeight(g_s.window);
        update_window_insets_locked(app, new_content_rect);
        g_s.rotation = rotation_from_config(app->config);
        LOGI("%s: window %dx%d rotation=%u", tag, g_s.window_w,
             g_s.window_h, g_s.rotation);
        refresh_mapping_locked(&send_info, &info_snap);
        client_fd = g_s.client_fd;
    }
    pthread_mutex_unlock(&g_s.lock);
    if (send_info) send_info_unlocked(client_fd, &info_snap);
    log_current_mapping(tag);
    pthread_mutex_unlock(&g_s.draw_lock);
}

/* Repaint after a resize: a blank window when no client is connected,
 * otherwise the last presented frame at the new size. Shared by
 * CONFIG_CHANGED and WINDOW_RESIZED so neither path can forget it. */
static void redraw_after_resize(void) {
    bool idle;
    pthread_mutex_lock(&g_s.lock);
    idle = !g_s.have_hello;
    pthread_mutex_unlock(&g_s.lock);
    if (idle) clear_window();
    else redraw_last_frame();
}

static void stop_server(void) {
    pthread_mutex_lock(&g_s.lock);
    g_s.resumed = false;
    g_s.vsync_running = false;
    next_vsync_gen_locked();
    scanout_target(NULL, 0, NULL);
    if (atomic_exchange(&g_s.running, false)) ++g_s.storage_generation;
    g_s.import_ticket = 0;
    g_s.guest_pick_ticket = 0;
    g_s.guest_pick_request_id = 0;
    g_s.guest_pick_client_fd = -1;
    g_s.guest_pick_app = ISWS_APP_COUNT;
    g_s.safari_ticket = 0;
    g_s.safari_request_id = 0;
    g_s.safari_client_fd = -1;
    g_s.auth_ticket = 0;
    g_s.auth_request_id = 0;
    g_s.auth_client_fd = -1;
    memset(&g_s.auth_req, 0, sizeof(g_s.auth_req));
    meb_reset();
    g_s.probe_requested = false;
    pthread_cond_signal(&g_s.probe_cond);
    if (g_s.listen_fd >= 0) shutdown(g_s.listen_fd, SHUT_RDWR);
    if (g_s.client_fd >= 0) shutdown(g_s.client_fd, SHUT_RDWR);
    pthread_mutex_unlock(&g_s.lock);
}

static void on_cmd(struct isws_host *app, int32_t cmd) {
    switch (cmd) {
        case APP_CMD_RESUME:
        case APP_CMD_PAUSE:
            if (cmd == APP_CMD_RESUME) retry_failed_listeners();
            pthread_mutex_lock(&g_s.lock);
            g_s.resumed = cmd == APP_CMD_RESUME;
            update_viewer_lifecycle_locked();
            pthread_mutex_unlock(&g_s.lock);
            break;
        case APP_CMD_START:
        case APP_CMD_STOP: {
            if (cmd == APP_CMD_STOP) {
                pthread_mutex_lock(&g_s.lock);
                g_s.resumed = false;
                update_viewer_lifecycle_locked();
                pthread_mutex_unlock(&g_s.lock);
            }
            set_vsync(cmd == APP_CMD_START);
            break;
        }
        case APP_CMD_INIT_WINDOW: {
            bool send_info = false;
            bool idle = false;
            isws_info_t info_snap;
            int client_fd = -1;
            pthread_mutex_lock(&g_s.draw_lock);
            pthread_mutex_lock(&g_s.lock);
            g_s.window = app->window;
            if (g_s.window) {
                /* Use the native window size: pinning explicit dimensions
                 * can keep width/height queries at the old buffer size. */
                ANativeWindow_setBuffersGeometry(g_s.window, 0, 0, WINDOW_FORMAT_RGBA_8888);
                g_s.window_w = ANativeWindow_getWidth(g_s.window);
                g_s.window_h = ANativeWindow_getHeight(g_s.window);
                update_window_insets_locked(app, true);
                if (!g_s.window_format_logged) {
                    g_s.window_format_logged = true;
                    LOGI("window %dx%d, format RGBA_8888, CPU swizzle BGRA->RGBA active",
                         g_s.window_w, g_s.window_h);
                }
                g_s.rotation = rotation_from_config(app->config);
                refresh_mapping_locked(&send_info, &info_snap);
                client_fd = g_s.client_fd;
                idle = !g_s.have_hello;
            }
            pthread_mutex_unlock(&g_s.lock);
            if (send_info) send_info_unlocked(client_fd, &info_snap);
            pthread_mutex_unlock(&g_s.draw_lock);
            if (idle) {
                clear_window();
                request_sysinfo_refresh();
            } else {
                redraw_last_frame();
            }
            log_current_mapping("init-window");
            break;
        }
        case APP_CMD_TERM_WINDOW: {
            pthread_mutex_lock(&g_s.draw_lock);
            pthread_mutex_lock(&g_s.lock);
            g_s.window = NULL;
            g_s.window_w = g_s.window_h = 0;
            g_s.mapping_valid = false;
            update_scanout_locked();
            g_s.focused = false;
            pthread_mutex_unlock(&g_s.lock);
            pthread_mutex_unlock(&g_s.draw_lock);
            break;
        }
        case APP_CMD_CONFIG_CHANGED: {
            /* 021: was an inline duplicate of on_window_size_changed
             * (kept by the 020 merge because the helper did not
             * redraw); now routes through the helper, which also
             * emits the "geometry config-changed:" line the inline
             * body never did. */
            on_window_size_changed(app, "config-changed", false);
            redraw_after_resize();
            break;
        }
        case APP_CMD_CONTENT_RECT_CHANGED:
        case APP_CMD_WINDOW_RESIZED: {
            /* 021: was unhandled entirely (fell through to default),
             * so a resize that arrived as WINDOW_RESIZED never
             * re-validated the mapping. Same path as CONFIG_CHANGED. */
            on_window_size_changed(app, "window-resized", cmd == APP_CMD_CONTENT_RECT_CHANGED);
            redraw_after_resize();
            break;
        }
        case APP_CMD_GAINED_FOCUS: {
            pthread_mutex_lock(&g_s.lock);
            g_s.focused = true;
            int fd = g_s.client_fd;
            bool ready = g_s.have_hello;
            bool visible = g_s.viewer_visible;
            pthread_mutex_unlock(&g_s.lock);
            if (fd >= 0 && ready) {
                if (visible) send_focus(fd, 1);
            } else if (!ready) {
                request_sysinfo_refresh();
            }
            break;
        }
        case APP_CMD_LOST_FOCUS: {
            pthread_mutex_lock(&g_s.lock);
            g_s.focused = false;
            int fd = g_s.client_fd;
            bool ready = g_s.have_hello;
            bool visible = g_s.viewer_visible;
            pthread_mutex_unlock(&g_s.lock);
            cancel_touches();
            if (fd >= 0 && ready && visible) send_focus(fd, 0);
            break;
        }
        case APP_CMD_DESTROY:
            stop_server();
            break;
        default:
            break;
    }
}

static bool init_server_state(struct isws_host *app) {
    isws_visibility_t visibility = {0};
    if (isws_init_visibility_epoch(&visibility) != 0) {
        LOGE("cannot initialize presenter epoch: %s", strerror(errno));
        return false;
    }
    pthread_mutex_lock(&g_s.lock);
    if (g_s.app) {
        pthread_mutex_unlock(&g_s.lock);
        LOGE("presenter already attached");
        return false;
    }
    pthread_mutex_lock(&g_s.send_lock);
    g_s.visibility = visibility;
    pthread_mutex_unlock(&g_s.send_lock);
    isws_sysinfo_init(&g_s.sysinfo);
    g_s.app = app;
    g_s.listen_status = (struct listener_status){0};
    bind_retry = (struct listener_retry){0};
    if (!g_s.launching) {
        g_s.launched_app = ISWS_APP_COUNT;
        isws_launch_opts_default(&g_s.launch_opts);
        g_s.have_launch_opts = false;
    }
    g_s.guest_pick_ticket = 0;
    g_s.guest_pick_request_id = 0;
    g_s.guest_pick_client_fd = -1;
    g_s.guest_pick_app = ISWS_APP_COUNT;
    g_s.safari_ticket = 0;
    g_s.safari_request_id = 0;
    g_s.safari_client_fd = -1;
    g_s.auth_ticket = 0;
    g_s.auth_request_id = 0;
    g_s.auth_client_fd = -1;
    memset(&g_s.auth_req, 0, sizeof(g_s.auth_req));
    meb_reset();
    g_s.window_format_logged = false;
    g_s.resumed = false;
    g_s.viewer_visible = true; /* the Activity covers it before its first frame */
    g_s.vsync_running = false;
    next_vsync_gen_locked();
    ++g_s.touch_session_gen;
    g_s.storage_pending = 0;
    memset(g_s.storage, 0, sizeof(g_s.storage));
    g_s.shared_runtime_kb = -1;
    g_s.back_down_ns = 0;
    g_s.back_long_triggered = false;
    g_s.last_vsync_ns = 0;
    g_s.stats_last_log_ns = now_ns();
    atomic_store(&g_s.running, true);
    pthread_mutex_unlock(&g_s.lock);
    return true;
}

static void finish_server(pthread_t *socket_worker) {
    stop_server();
    scanout_stop();
    if (socket_worker) pthread_join(*socket_worker, NULL);
    pthread_mutex_lock(&g_s.draw_lock);
    pthread_mutex_lock(&g_s.lock);
    if (socket_worker) {
        close(g_s.listen_fd);
        g_s.listen_fd = -1;
    }
    g_s.listen_status = (struct listener_status){0};
    reset_session_locked();
    g_s.focused = false;
    g_s.window = NULL;
    g_s.window_w = g_s.window_h = 0;
    g_s.app = NULL;
    pthread_mutex_unlock(&g_s.lock);
    pthread_mutex_unlock(&g_s.draw_lock);
}

static void start_probe(void) {
    pthread_mutex_lock(&g_s.lock);
    /* A root/storage query may still be running when Android recreates us. */
    if (!g_s.probe_started) {
        pthread_t thread;
        if (pthread_create(&thread, NULL, probe_thread, NULL) == 0) {
            g_s.probe_started = true;
            pthread_detach(thread);
        } else {
            LOGW("failed to start probe thread");
        }
    }
    g_s.probe_requested = true;
    pthread_cond_signal(&g_s.probe_cond);
    pthread_mutex_unlock(&g_s.lock);
}

/* ------------------------------------------------------------------ */
/* State snapshot for the Java launcher and agents                     */
/* ------------------------------------------------------------------ */

typedef struct {
    char *buf;
    size_t cap, len;
    bool overflow;
    unsigned depth;
    bool comma[8];
} json_t;

static void json_raw(json_t *j, const char *text, size_t n) {
    if (j->overflow || j->len + n >= j->cap) {
        j->overflow = true;
        return;
    }
    memcpy(j->buf + j->len, text, n);
    j->len += n;
    j->buf[j->len] = '\0';
}

static void json_fmt(json_t *j, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void json_fmt(json_t *j, const char *fmt, ...) {
    char tmp[96];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= sizeof(tmp)) j->overflow = true;
    else json_raw(j, tmp, (size_t)n);
}

/* ASCII-only output: JSON escapes for quotes, controls and every non-ASCII
 * code point, so the string is also valid Modified UTF-8 for JNI.
 * Malformed UTF-8 becomes U+FFFD. */
static void json_string(json_t *j, const char *s) {
    if (!s) {
        json_raw(j, "null", 4);
        return;
    }
    const unsigned char *p = (const unsigned char *)s;
    json_raw(j, "\"", 1);
    while (*p && !j->overflow) {
        uint32_t cp = *p;
        size_t n = 1;
        if (cp >= 0x80) {
            size_t want = cp >= 0xf0 && cp <= 0xf4 ? 4 : cp >= 0xe0 ? 3 : cp >= 0xc2 && cp < 0xe0 ? 2 : 0;
            uint32_t v = want == 4 ? cp & 0x07 : want == 3 ? cp & 0x0f : cp & 0x1f;
            for (n = 1; want && n < want && (p[n] & 0xc0) == 0x80; ++n) v = (v << 6) | (p[n] & 0x3f);
            bool valid = want && n == want && !(want == 3 && v < 0x800) && !(want == 4 && v < 0x10000) &&
                         v <= 0x10ffff && !(v >= 0xd800 && v <= 0xdfff);
            if (!valid) n = n ? n : 1;
            cp = valid ? v : 0xfffd;
        }
        if (cp == '"' || cp == '\\') {
            char esc[2] = {'\\', (char)cp};
            json_raw(j, esc, 2);
        } else if (cp >= 0x20 && cp < 0x7f) {
            char c = (char)cp;
            json_raw(j, &c, 1);
        } else if (cp < 0x10000) {
            json_fmt(j, "\\u%04x", (unsigned)cp);
        } else {
            cp -= 0x10000;
            json_fmt(j, "\\u%04x\\u%04x", 0xd800u + (unsigned)(cp >> 10), 0xdc00u + (unsigned)(cp & 0x3ff));
        }
        p += n;
    }
    json_raw(j, "\"", 1);
}

static void json_key(json_t *j, const char *key) {
    if (j->comma[j->depth]) json_raw(j, ",", 1);
    j->comma[j->depth] = true;
    if (key) {
        json_string(j, key);
        json_raw(j, ":", 1);
    }
}

static void json_open(json_t *j, const char *key, char brace) {
    json_key(j, key);
    json_raw(j, &brace, 1);
    if (j->depth + 1 < sizeof(j->comma)) j->comma[++j->depth] = false;
    else j->overflow = true;
}

static void json_close(json_t *j, char brace) {
    json_raw(j, &brace, 1);
    if (j->depth) --j->depth;
}

static void json_str(json_t *j, const char *key, const char *value) { json_key(j, key); json_string(j, value); }
static void json_bool(json_t *j, const char *key, bool value) { json_key(j, key); json_raw(j, value ? "true" : "false", value ? 4 : 5); }
static void json_i64(json_t *j, const char *key, int64_t value) { json_key(j, key); json_fmt(j, "%" PRId64, value); }
static void json_u64(json_t *j, const char *key, uint64_t value) { json_key(j, key); json_fmt(j, "%" PRIu64, value); }
static void json_dbl(json_t *j, const char *key, double value) { json_key(j, key); json_fmt(j, "%.2f", value); }

static size_t json_done(json_t *j) {
    if (j->overflow) {
        if (j->cap) j->buf[0] = '\0';
        return 0;
    }
    return j->len;
}

static const char *app_key_or_null(isws_app_t app) { return isws_app_key(app); }

size_t presenter_state_json(char *buf, size_t cap) {
    if (!buf || !cap) return 0;
    json_t j = {.buf = buf, .cap = cap};
    buf[0] = '\0';
    pthread_mutex_lock(&g_s.send_lock);
    uint64_t visibility_revision = g_s.visibility.revision;
    uint32_t visibility_state = g_s.visibility.state;
    pthread_mutex_unlock(&g_s.send_lock);
    struct scanout_stats so;
    int64_t now = now_ns();

    pthread_mutex_lock(&g_s.lock);
    scanout_get_stats(&so);
    const isws_sysinfo_t *sys = &g_s.sysinfo;
    json_open(&j, NULL, '{');
    json_i64(&j, "schema", 1);
    json_u64(&j, "serial", g_s.state_serial);

    json_open(&j, "build", '{');
#ifdef IOSWINE_AHB_SCANOUT
    json_bool(&j, "scanout", true);
#else
    json_bool(&j, "scanout", false);
#endif
#ifdef IOSWINE_SCANOUT_TWO_CREDITS
    json_bool(&j, "twoCredits", true);
#else
    json_bool(&j, "twoCredits", false);
#endif
#ifdef IOSWINE_SCANOUT_TIMING
    json_bool(&j, "timing", true);
#else
    json_bool(&j, "timing", false);
#endif
#ifdef __ANDROID_API__
    json_i64(&j, "minApi", __ANDROID_API__);
#endif
    json_i64(&j, "protocol", ISWS_VERSION);
    json_str(&j, "built", __DATE__ " " __TIME__);
    json_close(&j, '}');

    json_open(&j, "presenter", '{');
    json_bool(&j, "running", atomic_load(&g_s.running));
    json_bool(&j, "listening", g_s.listen_fd >= 0);
    json_str(&j, "listenStage", g_s.listen_status.stage ? g_s.listen_status.stage : "stopped");
    json_i64(&j, "listenErrno", g_s.listen_status.error);
    json_u64(&j, "listenAttempts", g_s.listen_status.attempts);
    json_bool(&j, "resumed", g_s.resumed);
    json_bool(&j, "focused", g_s.focused);
    json_bool(&j, "viewerVisible", g_s.viewer_visible);
    json_str(&j, "visibility", visibility_state == ISWS_VISIBILITY_STARTED ? "started" : "stopped");
    json_u64(&j, "visibilityRevision", visibility_revision);
    json_open(&j, "window", '{');
    json_i64(&j, "w", g_s.window ? g_s.window_w : 0);
    json_i64(&j, "h", g_s.window ? g_s.window_h : 0);
    json_close(&j, '}');
    json_open(&j, "mapping", '{');
    json_bool(&j, "valid", g_s.mapping_valid);
    if (g_s.mapping_valid) {
        int32_t x0, y0, x1, y1;
        isws_dest_rect(&g_s.mapping, &x0, &y0, &x1, &y1);
        json_i64(&j, "x", x0);
        json_i64(&j, "y", y0);
        json_i64(&j, "w", x1 - x0);
        json_i64(&j, "h", y1 - y0);
        json_dbl(&j, "scale", g_s.mapping.scale);
        json_i64(&j, "rotation", g_s.mapping.rotation);
    }
    json_close(&j, '}');
    json_close(&j, '}');

    isws_app_t session_app = g_s.have_hello ? resolve_guest_app_locked() : ISWS_APP_COUNT;
    json_open(&j, "session", '{');
    json_bool(&j, "connected", g_s.client_fd >= 0);
    json_bool(&j, "hello", g_s.have_hello);
    json_i64(&j, "pid", g_s.client_pid);
    json_str(&j, "app", app_key_or_null(session_app));
    json_str(&j, "appName", isws_app_name(session_app));
    json_i64(&j, "clientW", g_s.have_hello ? (int64_t)g_s.hello.width : 0);
    json_i64(&j, "clientH", g_s.have_hello ? (int64_t)g_s.hello.height : 0);
    json_i64(&j, "uptimeS", g_s.have_hello && g_s.session_start_ns > 0
                                ? (now - g_s.session_start_ns) / 1000000000LL : 0);
    bool fresh = g_s.have_hello && now - g_s.fps_win_start_ns <= 1000000000LL;
    json_dbl(&j, "fps", fresh ? g_s.current_fps : 0.0);
    json_u64(&j, "frames", g_s.frames_presented);
    json_u64(&j, "dropped", g_s.frames_dropped);
    json_u64(&j, "touches", g_s.touches_sent);
    json_u64(&j, "haptics", g_s.haptics_performed);
    json_u64(&j, "hapticsSkipped", g_s.haptics_skipped);
    json_str(&j, "statusBar", g_s.status_bar_style == ISWS_STATUS_BAR_LIGHT_CONTENT ? "light"
                              : g_s.status_bar_style == ISWS_STATUS_BAR_DARK_CONTENT ? "dark" : "");
    json_bool(&j, "statusBarHidden", (g_s.status_bar_flags & ISWS_STATUS_BAR_FLAG_HIDDEN) != 0);
    json_u64(&j, "statusBarUpdates", g_s.status_bar_updates);
    json_close(&j, '}');

    json_open(&j, "launcher", '{');
    json_str(&j, "selected", app_key_or_null(g_s.selected_app));
    json_bool(&j, "idle", launcher_idle_locked());
    json_bool(&j, "canImport", can_import_locked());
    json_bool(&j, "launching", g_s.launching);
    json_i64(&j, "elapsedS", g_s.launching ? (now - g_s.launch_start_ns) / 1000000000 : 0);
    json_i64(&j, "startEpoch", g_s.launch_start_epoch);
    json_str(&j, "failure", g_s.launch_failure);
    json_str(&j, "launchingApp", g_s.launching ? app_key_or_null(g_s.launched_app) : NULL);
    json_bool(&j, "stopping", g_s.stopping || g_s.launch_stop_requested);
    json_bool(&j, "importing", g_s.import_ticket != 0);
    json_bool(&j, "purging", g_s.purging);
    json_str(&j, "status", g_s.status_msg);
    json_i64(&j, "lastLaunchRc", g_s.last_launch_rc);
    if (g_s.have_session_stats) {
        json_open(&j, "lastSession", '{');
        json_u64(&j, "frames", g_s.last_session_frames);
        json_u64(&j, "dropped", g_s.last_session_dropped);
        json_i64(&j, "durationS", g_s.last_session_duration_s);
        json_close(&j, '}');
    }
    json_close(&j, '}');

    const isws_launch_opts_t *lo = &g_s.launch_opts;
    json_open(&j, "launch", '{');
    json_bool(&j, "known", g_s.have_launch_opts);
    json_str(&j, "renderer", isws_renderer_name(lo->renderer));
    json_str(&j, "screen", isws_screen_name(lo->screen));
    json_i64(&j, "credits", lo->credits);
    json_bool(&j, "liquidGlass", lo->liquid_glass);
    json_bool(&j, "trustd", lo->trustd);
    json_bool(&j, "yatteePlayback", lo->playback);
    json_bool(&j, "clipboard", lo->clipboard);
    json_close(&j, '}');

    json_open(&j, "bridges", '{');
    json_str(&j, "isws", g_s.have_hello ? "connected" : g_s.listen_fd >= 0 ? "listening" : "off");
    json_str(&j, "docPicker", g_s.guest_pick_ticket ? "guest-picking" : g_s.import_ticket ? "importing" : "ready");
    json_str(&j, "docPickerApp", g_s.guest_pick_ticket ? app_key_or_null(g_s.guest_pick_app) : NULL);
    json_str(&j, "safari", g_s.safari_ticket ? "open" : "ready");
    json_str(&j, "authTab", g_s.auth_ticket ? "open" : "ready");
    {
        static const char *const media_states[] = {"ready", "export", "share", "photoPick", "mediaSave"};
        int media = meb_current_kind();
        json_str(&j, "mediaBridge", media_states[media >= 0 && media <= MEB_KIND_MEDIA_SAVE ? media : 0]);
    }
    json_bool(&j, "clipboardEligible", g_s.launching && lo->clipboard && !g_s.launch_stop_requested &&
              g_s.have_hello && g_s.client_pid > 0 && g_s.client_pid == sys->clipboard_guest_pid);
    json_close(&j, '}');

    json_open(&j, "scanout", '{');
    json_bool(&j, "listening", so.listening);
#ifdef IOSWINE_AHB_SCANOUT
    const char *scanout_stage = atomic_load(&g_s.running) ? "waiting-for-presenter" : "stopped";
#else
    const char *scanout_stage = "disabled";
#endif
    json_str(&j, "listenStage", so.listener.stage ? so.listener.stage : scanout_stage);
    json_i64(&j, "listenErrno", so.listener.error);
    json_u64(&j, "listenAttempts", so.listener.attempts);
    json_bool(&j, "active", so.active);
    json_key(&j, "generation");
    json_fmt(&j, "\"%016" PRIx64 "\"", so.generation);
    json_i64(&j, "credits", so.credits);
    json_i64(&j, "canvasW", so.canvas_w);
    json_i64(&j, "canvasH", so.canvas_h);
    json_i64(&j, "ahbW", so.ahb_w);
    json_i64(&j, "ahbH", so.ahb_h);
    json_i64(&j, "ahbStride", so.ahb_stride);
    json_i64(&j, "ahbFormat", so.ahb_format);
    json_u64(&j, "submitted", so.submitted);
    json_u64(&j, "completed", so.completed);
    json_u64(&j, "declined", so.declined);
    json_u64(&j, "lastFrame", so.last_frame);
    json_dbl(&j, "fps", so.fps);
    json_open(&j, "timing", '{');
    json_bool(&j, "build", so.timing_build);
    json_i64(&j, "scope", so.timing_scope);
    json_i64(&j, "display", so.timing_display);
    json_i64(&j, "mode", so.timing_mode);
    json_i64(&j, "periodNs", so.timing_period_ns);
    json_bool(&j, "vote60", so.timing_vote60);
    json_bool(&j, "voted", so.timing_voted);
    json_u64(&j, "tagged", so.tagged);
    json_u64(&j, "prefetched", so.prefetched);
    json_u64(&j, "inflight", so.inflight);
    json_u64(&j, "late", so.late);
    json_u64(&j, "timeouts", so.timeouts);
    json_u64(&j, "unavailable", so.unavailable);
    json_u64(&j, "untraced", so.untraced);
    json_u64(&j, "wrongDisplay", so.wrong_display);
    json_close(&j, '}');
    json_close(&j, '}');

    json_open(&j, "device", '{');
    json_bool(&j, "probed", sys->probed);
    json_bool(&j, "root", sys->root_available);
    json_str(&j, "selinux", sys->selinux);
    json_i64(&j, "dataTotalKb", sys->data_total_kb);
    json_i64(&j, "dataAvailKb", sys->data_avail_kb);
    json_bool(&j, "loaderRunning", sys->loader_running);
    json_bool(&j, "launchShRunning", sys->launch_sh_running);
    json_i64(&j, "launchShPid", sys->launch_sh_pid);
    json_bool(&j, "trustdRunning", sys->trustd_running);
    json_i64(&j, "trustdPid", sys->trustd_pid);
    json_bool(&j, "metalHelperRunning", sys->metal_helper_running);
    json_bool(&j, "avHelperRunning", sys->av_helper_running);
    json_i64(&j, "sessionAgeS", sys->session_age_s);
    json_i64(&j, "loaderPid", sys->loader_running ? sys->loader_pid : 0);
    json_str(&j, "gpuSelected", sys->gpu_selected);
    json_str(&j, "loaderSha256", sys->loader_info.exists ? sys->loader_info.sha256 : "");
    json_i64(&j, "loaderMtime", sys->loader_info.exists ? sys->loader_info.mtime_sec : 0);
    json_str(&j, "release", sys->release_txt);
    json_open(&j, "staged", '[');
    for (uint32_t i = 0; i < sys->staged_count && i < ISWS_MAX_STAGED_BUNDLES; ++i) {
        json_key(&j, NULL);
        json_string(&j, sys->staged[i]);
    }
    json_close(&j, ']');
    json_close(&j, '}');

    json_open(&j, "lastRun", '{');
    json_bool(&j, "known", sys->has_last_run);
    json_i64(&j, "startEpoch", sys->log_start_epoch);
    json_str(&j, "app", sys->last_app);
    json_i64(&j, "exit", sys->last_exit_code);
    json_i64(&j, "durationS", sys->last_duration_s);
    json_i64(&j, "frames", sys->last_frames);
    json_str(&j, "crash", sys->last_crash);
    json_str(&j, "settings", sys->last_settings);
    json_bool(&j, "gpu", sys->last_gpu_session);
    json_bool(&j, "trustdActive", sys->last_trustd_active);
    json_bool(&j, "playbackReady", sys->last_playback_ready);
    json_bool(&j, "playbackFailed", sys->last_playback_failed);
    json_bool(&j, "clipboardReady", sys->last_clipboard_ready);
    json_close(&j, '}');

    json_open(&j, "storage", '{');
    json_i64(&j, "sharedKb", g_s.shared_runtime_kb);
    json_open(&j, "apps", '[');
    for (int app = 0; app < ISWS_APP_COUNT; ++app) {
        const app_storage_t *st = &g_s.storage[app];
        json_open(&j, NULL, '{');
        json_str(&j, "app", isws_app_key((isws_app_t)app));
        json_str(&j, "name", isws_app_name((isws_app_t)app));
        json_bool(&j, "measured", st->measured);
        json_bool(&j, "pending", (g_s.storage_pending >> app) & 1u);
        json_i64(&j, "bundleKb", st->measured ? st->bundle_kb : -1);
        json_i64(&j, "privateKb", st->measured ? st->persistent_kb : -1);
        json_i64(&j, "purgeableKb", st->measured ? st->purgeable_kb : -1);
        json_close(&j, '}');
    }
    json_close(&j, ']');
    json_close(&j, '}');
    json_close(&j, '}');
    pthread_mutex_unlock(&g_s.lock);
    return json_done(&j);
}

size_t presenter_log_json(char *buf, size_t cap) {
    if (!buf || !cap) return 0;
    json_t j = {.buf = buf, .cap = cap};
    buf[0] = '\0';
    pthread_mutex_lock(&g_s.lock);
    json_open(&j, NULL, '{');
    json_bool(&j, "probed", g_s.sysinfo.probed);
    json_str(&j, "crash", g_s.sysinfo.last_crash);
    json_i64(&j, "startEpoch", g_s.sysinfo.log_start_epoch);
    json_str(&j, "tail", g_s.sysinfo.log_tail);
    json_close(&j, '}');
    pthread_mutex_unlock(&g_s.lock);
    return json_done(&j);
}

/* ------------------------------------------------------------------ */
/* Activity attachment (UI thread)                                     */
/* ------------------------------------------------------------------ */

bool presenter_attach(struct isws_host *host) {
    if (!host || !init_server_state(host)) return false;
    try_listeners();
    pthread_mutex_lock(&g_s.lock);
    g_s.storage_pending = (1u << ISWS_APP_COUNT) - 1u; /* fill every app card */
    pthread_mutex_unlock(&g_s.lock);
    start_probe();
    /* Build stamp (020): the date/time the .so was compiled, so the
     * device log proves which presenter build is running and a stale
     * APK is detectable from logcat alone. */
    LOGI("ioswine-surface server started (protocol v%d, built %s %s)",
         ISWS_VERSION, __DATE__, __TIME__);
    return true;
}

void presenter_detach(void) {
    finish_server(g_s.listen_fd >= 0 ? &g_socket_worker : NULL);
    LOGI("ioswine-surface server stopped");
}

void presenter_command(int32_t cmd) {
    struct isws_host *app = g_s.app; /* written only by attach/detach on this thread */
    if (app) on_cmd(app, cmd);
}
