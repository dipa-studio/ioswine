/*
 * cadisplay.c - CoreAnimation local display layer for ioswine (task 012).
 *
 * See cadisplay.h and the service contract. Freestanding C11, no libc. Only
 * the present and iosurface functions listed in the contract are
 * called; no socket/memfd/mmap syscalls here (present.c and
 * iosurface.c own those). No function-pointer tables in static
 * data. memcpy is declared manually, following present.c.
 *
 * Zero-copy note (real display): for a 1080-wide surface
 * iosurface.c stores bytes_per_row aligned up to 64 bytes (4352),
 * while present_stride() is width * 4 (4320), so
 * cadisplay_is_zero_copy() is 0 and every frame takes the copy
 * path. That is correct behaviour for display correctness: the
 * presenter reads its memfd with stride 4320, so presenting a
 * 4352-stride surface memfd directly would shear the image. The
 * copy path handles the mismatch row by row. Zero-copy becomes
 * reachable for the real display only if iosurface.c stops
 * aligning the reported bytesPerRow (or present.c accepts a
 * stride override); that is an orchestrator decision, not a
 * cadisplay.c change. The host test proves the zero-copy path
 * with a surface whose bytes_per_row equals the stride.
 *
 * Present-buffer fd note: present.c uses ONE memfd for both
 * buffers (buffer 1 starts at offset stride*height in the same
 * memfd), so a present_buffer_fd() getter would return the same
 * fd for both indices. cadisplay_set_present_fd() therefore
 * cannot distinguish the two buffers by fd alone; the fd match
 * picks the lowest matching index that is not in flight. Distinct
 * per-buffer fds (separate memfds in present.c) would make the
 * match exact; until then the copy path is the reliable one.
 *
 * No em dashes are used in this file.
 */
#include "cadisplay.h"
#include "lsk_klock.h"
#include "attributegraph.h"
#include "screen_geometry.h"

#if !defined(CADISPLAYLINK_HOST_TEST) && defined(__aarch64__)
#include "linux.h"
extern const char *lsk_getenv(const char *name);
extern uint64_t lsk_mach_absolute_time(void) __asm__("_mach_absolute_time");
extern int lsk_mach_timebase_info(void *info) __asm__("_mach_timebase_info");
extern int lsk_clock_gettime(int clk_id, void *tp) __asm__("_clock_gettime");
#endif

/* Forward declaration: the display-link registry (defined at the
 * end of this file, ioswine 021 lane 02) is cleared whenever the
 * display layer resets, so stale link records never outlive a
 * re-init or shutdown. */
static void cdl_reset_all(void);

/* memcpy, declared manually (freestanding; same pattern as
 * present.c). The copy path is the only user. */
void *memcpy(void *dst, const void *src, size_t n);
void *memset(void *dst, int v, size_t n);

/* ------------------------------------------------------------------ */
/* State                                                                */
/* ------------------------------------------------------------------ */

static int g_inited;
static uint32_t g_width;
static uint32_t g_height;
static uint32_t g_scale;
static uint32_t g_refresh_hz;
static int64_t g_last_vsync_ns;
static uint64_t g_last_frame_id;
static uint32_t g_current_surface_id;
static uint32_t g_frames_presented;
static uint32_t g_frames_zero_copy;
static uint32_t g_frames_copied;
static int g_next_index;          /* preferred copy-path buffer, 0/1 */
static int g_present_fd[2];       /* registered present buffer fds, -1 = unset */

/* FIFO of buffer indices with a PRESENT sent and no FRAME_DONE yet.
 * At most 2 entries (ISWS_NUM_BUFFERS). Each FRAME_DONE acks
 * exactly one PRESENT, in order, so cadisplay_on_vsync frees the
 * head. A buffer is never reused while it is in this queue. */
static int g_flight_q[2];
static int g_flight_len;

/* ------------------------------------------------------------------ */
/* Helpers                                                              */
/* ------------------------------------------------------------------ */

static int ca_in_flight(int index) {
    int i;
    for (i = 0; i < g_flight_len; i++) {
        if (g_flight_q[i] == index) return 1;
    }
    return 0;
}

static void ca_mark_presented(int index) {
    if (g_flight_len < 2) {
        g_flight_q[g_flight_len] = index;
        g_flight_len++;
    }
}

static void ca_mark_acked(void) {
    int i;
    if (g_flight_len <= 0) return;
    for (i = 1; i < g_flight_len; i++) g_flight_q[i - 1] = g_flight_q[i];
    g_flight_len--;
}

/* Copy `rows` rows of `row_bytes` bytes from a surface (row stride
 * `src_stride`) into a present buffer (row stride `dst_stride`).
 * Row-by-row so a surface whose bytes_per_row differs from the
 * present stride (the 64-byte alignment case) still copies the
 * correct pixels. */
static void ca_copy_rows(uint8_t *dst, uint32_t dst_stride,
                         const uint8_t *src, uint32_t src_stride,
                         uint32_t rows, uint32_t row_bytes) {
    uint32_t r;
    for (r = 0; r < rows; r++) {
        memcpy(dst + (size_t)r * dst_stride,
               src + (size_t)r * src_stride, row_bytes);
    }
}

static void ca_reset(void) {
    g_inited = 0;
    g_width = 0;
    g_height = 0;
    g_scale = 0;
    g_refresh_hz = CADISPLAY_REFRESH_HZ;
    g_last_vsync_ns = -1;
    g_last_frame_id = (uint64_t)-1;
    g_current_surface_id = 0;
    g_frames_presented = 0;
    g_frames_zero_copy = 0;
    g_frames_copied = 0;
    g_next_index = 0;
    g_present_fd[0] = -1;
    g_present_fd[1] = -1;
    g_flight_q[0] = 0;
    g_flight_q[1] = 0;
    g_flight_len = 0;
    cdl_reset_all();
}

/* ------------------------------------------------------------------ */
/* Lifecycle                                                            */
/* ------------------------------------------------------------------ */

int cadisplay_init(uint32_t width, uint32_t height, uint32_t scale) {
    if (width == 0 || height == 0 || scale == 0) return -1;
    ca_reset();
    g_width = width;
    g_height = height;
    g_scale = scale;
    g_inited = 1;
    return 0;
}

void cadisplay_shutdown(void) {
    ca_reset();
}

int cadisplay_connected(void) {
    return (g_inited && present_connected()) ? 1 : 0;
}

/* ------------------------------------------------------------------ */
/* Vsync                                                                */
/* ------------------------------------------------------------------ */

int cadisplay_on_vsync(int64_t vsync_ns) {
    uint64_t fid;
    if (!g_inited) return -1;
    g_last_vsync_ns = vsync_ns;
    fid = present_last_frame_id();
    if (fid != (uint64_t)-1) g_last_frame_id = fid;
    ca_mark_acked();
    return 0;
}

int64_t cadisplay_next_vsync_ns(void) {
    int64_t period;
    if (!g_inited || g_last_vsync_ns < 0) return -1;
    period = 1000000000LL / (int64_t)g_refresh_hz;
    return g_last_vsync_ns + period;
}

/* ------------------------------------------------------------------ */
/* Zero-copy eligibility                                                */
/* ------------------------------------------------------------------ */

int cadisplay_is_zero_copy(uint32_t surface_id) {
    iosurface_surface s;
    if (iosurface_get_surface(surface_id, &s) != KERN_SUCCESS) return 0;
    if (s.lock_count != 0) return 0;
    if (s.pixel_format != IOSURFACE_PIXEL_FORMAT_BGRA) return 0;
    if (s.bytes_per_row != present_stride()) return 0;
    return 1;
}

/* ------------------------------------------------------------------ */
/* Frame forwarding                                                     */
/* ------------------------------------------------------------------ */

int cadisplay_on_frame(uint32_t surface_id) {
    return cadisplay_on_frame_damage(surface_id, NULL, 0);
}

int cadisplay_on_frame_damage(uint32_t surface_id, const isws_rect_t *damage,
                              uint32_t damage_count) {
    iosurface_surface s;
    int fd;
    int i;
    int idx;
    uint8_t *fb;
    uint32_t rows;
    uint32_t row_bytes;
    uint32_t stride;

    if (!g_inited) return -1;
    if (damage_count > ISWS_MAX_DAMAGE) return -1;
    if (damage_count > 0 && damage == NULL) return -1;
    if (iosurface_get_surface(surface_id, &s) != KERN_SUCCESS) return -1;
    if (s.lock_count != 0) return -1;
    if (s.addr == NULL) return -1;

    /* Zero-copy: format/stride match and the surface memfd matches
     * a registered present buffer fd. Pick the lowest matching
     * index that is not in flight. */
    if (cadisplay_is_zero_copy(surface_id) &&
        iosurface_fd(surface_id, &fd) == KERN_SUCCESS && fd >= 0) {
        for (i = 0; i < 2; i++) {
            if (g_present_fd[i] != fd) continue;
            if (ca_in_flight(i)) continue;
            if (present_present(i, damage, damage_count) != 0) return -1;
            ca_mark_presented(i);
            g_frames_presented++;
            g_frames_zero_copy++;
            g_next_index = 1 - i;
            return 0;
        }
        /* No matching index free: fall through to the copy path. */
    }

    /* Copy path: prefer the alternating next index, take the other
     * one if it is busy, give up if both are in flight. */
    if (!ca_in_flight(g_next_index)) {
        idx = g_next_index;
    } else if (!ca_in_flight(1 - g_next_index)) {
        idx = 1 - g_next_index;
    } else {
        return -1;
    }
    fb = present_framebuffer(idx);
    if (fb == NULL) return -1;
    stride = present_stride();
    if (stride == 0) return -1;
    rows = s.height < g_height ? s.height : g_height;
    row_bytes = s.bytes_per_row < stride ? s.bytes_per_row : stride;
    /* Partial copy: the surface is shorter than the display, or its
     * rows are narrower than the present stride. The rows and the
     * right-hand strip the copy does not cover would otherwise keep
     * the previous frame's pixels (stale garbage on screen), so
     * clear the whole destination buffer first, then copy. The
     * full-size case skips the clear: every byte is overwritten. */
    if (rows < g_height || row_bytes < stride) {
        memset(fb, 0, (size_t)stride * g_height);
    }
    ca_copy_rows(fb, stride, (const uint8_t *)s.addr, s.bytes_per_row,
                 rows, row_bytes);
    if (present_present(idx, damage, damage_count) != 0) return -1;
    ca_mark_presented(idx);
    g_frames_presented++;
    g_frames_copied++;
    g_next_index = 1 - idx;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Present fds and current surface                                      */
/* ------------------------------------------------------------------ */

int cadisplay_set_present_fd(int index, int fd) {
    if (index < 0 || index > 1) return -1;
    g_present_fd[index] = fd;
    return 0;
}

uint32_t cadisplay_current_surface(void) {
    return g_current_surface_id;
}

void cadisplay_set_current_surface(uint32_t surface_id) {
    g_current_surface_id = surface_id;
}

uint32_t cadisplay_find_display_surface(void) {
    uint32_t count;
    uint32_t best = 0;
    uint32_t best_seed = 0;
    uint32_t found = 0;
    uint32_t id;
    iosurface_surface s;

    if (!g_inited) return 0;
    count = iosurface_surface_count();
    if (count == 0) return 0;
    /* Seed-aware preference (Lane R): the
     * seed increments on every unlock, so the highest seed is the
     * surface whose frame most recently finished. Prefer it; on a
     * seed tie fall back to most-recently-created (highest id,
     * since ids increase with creation time). Stop once every live
     * surface has been seen. */
    for (id = 1; id <= CADISPLAY_MAX_SURFACE_SCAN && found < count; id++) {
        if (iosurface_get_surface(id, &s) != KERN_SUCCESS) continue;
        found++;
        if (s.width == g_width && s.height == g_height &&
            s.pixel_format == IOSURFACE_PIXEL_FORMAT_BGRA) {
            if (best == 0 || s.seed > best_seed ||
                (s.seed == best_seed && id > best)) {
                best = id;
                best_seed = s.seed;
            }
        }
    }
    return best;
}

/* ------------------------------------------------------------------ */
/* Surface fd / seed helpers                                            */
/* ------------------------------------------------------------------ */

int cadisplay_surface_fd(uint32_t surface_id, int *fd_out) {
    if (fd_out == NULL) return -1;
    if (iosurface_fd(surface_id, fd_out) != KERN_SUCCESS) return -1;
    return 0;
}

int cadisplay_surface_seed(uint32_t surface_id, uint32_t *seed_out) {
    iosurface_surface s;
    if (seed_out == NULL) return -1;
    if (iosurface_get_surface(surface_id, &s) != KERN_SUCCESS) return -1;
    *seed_out = s.seed;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Info                                                                 */
/* ------------------------------------------------------------------ */

int cadisplay_info(cadisplay_info_t *out) {
    if (out == NULL || !g_inited) return -1;
    out->width = g_width;
    out->height = g_height;
    out->scale = g_scale;
    out->refresh_hz = g_refresh_hz;
    out->last_vsync_ns = g_last_vsync_ns;
    out->last_frame_id = g_last_frame_id;
    out->current_surface_id = g_current_surface_id;
    out->frames_presented = g_frames_presented;
    out->frames_zero_copy = g_frames_zero_copy;
    out->frames_copied = g_frames_copied;
    return 0;
}

/* ------------------------------------------------------------------ */
/* IOKit table (Lane I). Strings only,  */
/* no function pointers. Trace-gating rule (that doc section 4.2):    */
/* register only IOSurfaceRoot first; register a display service      */
/* only after the trace shows a match for its class, or the full      */
/* table if CA's local display fails with only IOSurfaceRoot. All     */
/* six use iokit_register_service with a hand-built blob (not         */
/* _simple), kind GENERIC. The device-id / num_cores values are       */
/* placeholders (0 and 1); the real Adreno 730 values are unknown.   */
/* ------------------------------------------------------------------ */

static const cadisplay_iokit_service_t cadisplay_iokit_services_table[] = {
    { "IOMobileFramebuffer", "IOMobileFramebuffer",
      "IOName=IOMobileFramebuffer;IOFBTransform=0;IOFBDependentIndex=0;IOFBDependentID=0;IOFBMemorySize=18432000;IODisplayParameters={brightness={value=65536;max=65536}}" },
    { "AppleCLCD", "AppleCLCD",
      "IOName=AppleCLCD;IOFBTransform=0;IOFBDependentIndex=0;IOFBDependentID=0;IOFBMemorySize=18432000;IODisplayParameters={brightness={value=65536;max=65536}}" },
    { "IODisplay", "IODisplay",
      "IOName=IODisplay;DisplayVendorID=1552;DisplayProductName=Color LCD;DisplayPixelDimensions=1179x2556;IODisplayParameters={brightness={value=65536;max=65536}}" },
    { "IOAccelerator", "IOAccelerator",
      "IOName=IOAccelerator;model=Adreno 730;vendor-id=0x17CB;device-id=0;VRAM,totalMB=8192;GPUConfigurationVariable={num_cores=1}" },
    { "AGXAccelerator", "AGXAccelerator",
      "IOName=AGXAccelerator;model=Adreno 730;vendor-id=0x17CB;device-id=0;VRAM,totalMB=8192;GPUConfigurationVariable={num_cores=1}" },
    { "AppleARMBacklight", "AppleARMBacklight",
      "IOName=AppleARMBacklight;IODisplayParameters={brightness={value=65536;max=65536}}" },
};

const cadisplay_iokit_service_t *cadisplay_iokit_services(uint32_t *count_out) {
    if (count_out != NULL) *count_out = 6;
    return cadisplay_iokit_services_table;
}

/* ------------------------------------------------------------------ */
/* CADisplayLink (ioswine 021 lane 02)                                  */
/*                                                                      */
/* Crash (B): +[CADisplayLink(CADisplayLinkPrivate)                     */
/* displayLinkWithDisplay:target:selector:] faults at +84               */
/* (0x183f96b9c) with x8=0. The display object exists (UIScreen        */
/* works through it: -[UIScreen _mainDisplayInit] calls                */
/* +[CADisplay mainDisplay], and the app has windows), but its         */
/* backing CA::Display* is NULL: with no render server,                */
/* CA::Display::ensure_displays never populated it (the display        */
/* query, MIG 40231 _CASGetDisplays, has no thread answering it).      */
/* The factory loads that NULL internal and dereferences it.           */
/* The same fault fires for a nil display argument. The fix never      */
/* lets the real factory run: both factory methods and every           */
/* instance method the app can call on the link are swizzled to a      */
/* registry here. A link is a genuine CADisplayLink instance           */
/* (class_createInstance, no init call, so no QuartzCore code ever     */
/* touches the broken internal); its callbacks fire on the main queue. */
/*                                                                      */
/* Threading: carender posts fires from its engine thread; the         */
/* periodic snapshot pump posts one coalesced pulse to main. Creation, */
/* invalidation and property sets normally run on the app thread. The */
/* cross-thread fields are volatile; the async fire carries the        */
/* slot index plus a generation counter, so a fire posted before an    */
/* invalidate-and-reuse is dropped instead of firing the wrong         */
/* target. The registry never frees a slot while a fire may be in     */
/* flight: slots are only marked invalid, and reuse bumps the          */
/* generation.                                                          */
/*                                                                      */
/* No function-pointer tables in static data: the runtime functions    */
/* are resolved once at install time into individual statics, the      */
/* same pattern snapshot.c (g_syms) and carender.c use.                */
/* ------------------------------------------------------------------ */

/* dyld4::gAPIs in libdyld (__TPRO_CONST), pinned 23G90 cache.
 * Same addresses snapshot.c and carender.c use. */
#define CDL_GAPIS_ADDR         0x1ec954040ULL
#define CDL_GAPIS_OBJ_DISC     0x63faULL
#define CDL_SLOT_DLSYM         16ULL
#define CDL_DIV_DLSYM          0x839dULL

/* Maximum distinct (runloop, mode) registrations tracked per display link. */
#define CDL_MAX_REGS 8u

typedef struct {
    void *loop_key;  /* NULL = main run loop, else CFRunLoopRef (or NSRunLoop* when CF unavailable) */
    void *mode;      /* retained NSRunLoopMode / CFStringRef, or NULL */
    int is_cf;       /* 1 if attached to r->cf_rl via CFRunLoopAddSource */
} cdl_reg_t;

/* CADisplayLink holds its target until invalidation. */
typedef struct {
    void *link;
    void *target;
    void *selector;
    void *display;
    volatile int valid;
    volatile int invalidated;
    volatile int paused;
    int preferred_fps;        /* 0 = maximum rate */
    uint32_t divisor;         /* ticks per fire, from preferred_fps */
    uint64_t tick_count;
    uint64_t fire_count;
    volatile int64_t timestamp_ns;        /* mach clock, slot of the callback in progress / last run */
    volatile int64_t target_timestamp_ns; /* mach clock, its next deadline */
    /* Latest display slot assigned to each destination. A callback reads
     * the newest slot when it runs, never the time it was queued. */
    int64_t main_slot_ns, main_target_ns;
    int64_t cf_slot_ns, cf_target_ns;
    int main_pending;         /* vsync path: one queued main callback at most */
    int64_t duration_ns;      /* 1/60 s */
    float rate_min, rate_max, rate_pref;
    uint32_t generation;
    cdl_reg_t regs[CDL_MAX_REGS];
    uint32_t reg_count;
    /* Non-main run loop delivery (React Native JS thread): a version-0
     * CFRunLoopSource on that thread's CFRunLoop. Guarded by
     * g_cdl_cf_locks[idx] so add/remove/signal/invalidate never race. */
    void *cf_rl;
    void *cf_src;
    uint32_t cf_gen;
} cdl_rec_t;

static cdl_rec_t g_cdl_links[CADISPLAYLINK_MAX_LINKS];
/* Lock order: g_cdl_cf_locks[idx] (outer) -> g_cdl_lock (inner, leaf).
 * Kept outside cdl_rec_t so zeroing a reused slot never clears a lock.
 * Never hold either lock across objc_msgSend, objc_release, autorelease,
 * class_createInstance or dispatch_async_f. */
static int g_cdl_lock;
static int g_cdl_cf_locks[CADISPLAYLINK_MAX_LINKS];
static uint32_t g_cdl_generation;
static uint64_t g_cdl_ticks;
static uint64_t g_cdl_fired;
static uint64_t g_cdl_dropped;
static uint32_t g_cdl_created;
static uint32_t g_cdl_faults_avoided;
static _Atomic int g_cdl_hooks_installed;
static int64_t g_cdl_clock_offset_ns;
static int g_cdl_clock_offset_valid;
static uint64_t g_cdl_summary_at;
static void *g_cdl_link_class;
/* One bit per registered slot. The timer can skip an empty registry
 * without reading records owned by the app thread. */
_Static_assert(CADISPLAYLINK_MAX_LINKS <= 64, "registered links must fit in the mask");
static uint64_t g_cdl_added_mask;
static int g_cdl_snapshot_pending;
/* Latest snapshot pump slot (Mach ns) and period, for the main-queue turn. */
static int64_t g_cdl_pulse_ts;
static int64_t g_cdl_pulse_interval;
static uint64_t g_cdl_mode_skipped;
static int g_cdl_mode_gate;
static _Atomic int g_cdl_trace;
static unsigned g_cdl_trace_pulses;
static unsigned g_cdl_trace_drained;
static void cdl_trace_check_hooks(void);

/* Runtime functions, resolved once at install time. */
static void *(*cdl_p_objc_getClass)(const char *);
static void *(*cdl_p_sel_registerName)(const char *);
static const char *(*cdl_p_sel_getName)(void *);
static void *(*cdl_p_class_getClassMethod)(void *, void *);
static void *(*cdl_p_class_getInstanceMethod)(void *, void *);
static void *(*cdl_p_method_setImplementation)(void *, void *);
static int (*cdl_p_class_addMethod)(void *, void *, void *, const char *);
static void (*cdl_p_orig_dealloc)(void *, void *);
static void *(*cdl_p_class_createInstance)(void *, size_t);
static void *(*cdl_p_retain)(void *);
static void (*cdl_p_release)(void *);
static void *(*cdl_p_autorelease)(void *);
static void *(*cdl_p_dispatch_get_main_queue)(void);
static void (*cdl_p_dispatch_async_f)(void *, void *, void (*)(void *));
static void (*cdl_p_msgsend3)(void *, void *, void *);
static void *(*cdl_p_uiscreen_orig_disp_cfg)(void *, void *);
static void *(*cdl_p_uiscreen_orig_init)(void *, void *, void *, _Bool);
static void *g_cdl_uiscreen_fallback_cfg;
static void *g_cdl_main_queue;
static const char *(*cdl_p_object_getClassName)(void *);
static void *(*cdl_p_method_getImplementation)(void *);

/* CoreFoundation run-loop sources, resolved at install; any missing symbol
 * keeps every link on the main queue. */
typedef struct {
    long version;
    void *info;
    const void *(*retain)(const void *);
    void (*release)(const void *);
    void *(*copy_description)(const void *);
    unsigned char (*equal)(const void *, const void *);
    unsigned long (*hash)(const void *);
    void (*schedule)(void *, void *, void *);
    void (*cancel)(void *, void *, void *);
    void (*perform)(void *);
} cdl_cf_source_ctx_t;
static void *(*cdl_p_cf_source_create)(void *, long, cdl_cf_source_ctx_t *);
static void (*cdl_p_cf_add_source)(void *, void *, void *);
static void (*cdl_p_cf_remove_source)(void *, void *, void *);
static void (*cdl_p_cf_source_signal)(void *);
static void (*cdl_p_cf_source_invalidate)(void *);
static void (*cdl_p_cf_wakeup)(void *);
static void *(*cdl_p_cf_retain)(void *);
static void (*cdl_p_cf_release)(void *);
static unsigned char (*cdl_p_cf_equal)(const void *, const void *);
static void *(*cdl_p_cf_get_main)(void);
static void *(*cdl_p_cf_copy_current_mode)(void *);
static void *g_cdl_cf_common_modes;
static int g_cdl_cf_ready;

/* FBSDisplayMonitor (FrontBoardServices) fallbacks. */
static void *(*cdl_p_fbs_orig_init)(void *, void *, void *, void *);
static void *(*cdl_p_fbs_orig_main_cfg)(void *, void *);
static void *(*cdl_p_fbs_orig_main_ident)(void *, void *);
static void *(*cdl_p_fbs_orig_connected)(void *, void *);
static void *(*cdl_p_fbs_orig_cfg_for_ident)(void *, void *, void *);
static void *(*cdl_p_nsobject_init)(void *, void *);
static int g_cdl_fbs_installed;
static int g_cdl_fbs_fallback_logged;
static int g_cdl_fbs_retry_pending;
static int g_cdl_fbs_watcher_added;

#ifdef CADISPLAYLINK_HOST_TEST
static const cdl_ops_t *g_cdl_ops;
#endif

/* ------------------------------------------------------------------ */
/* Logging                                                              */
/* ------------------------------------------------------------------ */

static size_t cdl_strlen(const char *s) {
    size_t n = 0;
    while (s && s[n]) n++;
    return n;
}

static void cdl_log(const char *s) {
    size_t n;
    if (!s) return;
    n = cdl_strlen(s);
    if (n == 0) return;
#ifdef CADISPLAYLINK_HOST_TEST
    if (g_cdl_ops && g_cdl_ops->log_fn) g_cdl_ops->log_fn(s, n);
#elif defined(__aarch64__)
    (void)sys_write(2, s, n);
#else
    /* Plain host build (cadisplay_test, cadisplay_stale_test): no
     * sys_write here; the link code is never exercised on host. */
#endif
}

static void cdl_log_u64(const char *prefix, uint64_t v) {
    char buf[128];
    char num[24];
    size_t pos = 0;
    size_t n = 0;
    uint64_t t = v;
    size_t i;
    if (v == 0) {
        num[n++] = '0';
    } else {
        char rev[24];
        size_t rn = 0;
        while (t > 0 && rn < sizeof(rev)) {
            rev[rn++] = (char)('0' + (t % 10));
            t /= 10;
        }
        while (rn > 0) num[n++] = rev[--rn];
    }
    while (prefix[pos] && pos < sizeof(buf) - 32) {
        buf[pos] = prefix[pos];
        pos++;
    }
    for (i = 0; i < n && pos < sizeof(buf) - 2; i++) buf[pos++] = num[i];
    buf[pos++] = '\n';
    buf[pos] = '\0';
    cdl_log(buf);
}

static void cdl_log_ptr(const char *prefix, const void *p) {
    char buf[128];
    char num[24];
    size_t pos = 0;
    size_t n = 0;
    uint64_t v = (uint64_t)(uintptr_t)p;
    size_t i;
    int started = 0;
    int shift;
    if (v == 0) {
        num[n++] = '0';
    } else {
        for (shift = 60; shift >= 0; shift -= 4) {
            int d = (int)((v >> shift) & 0xfULL);
            if (d == 0 && !started) continue;
            started = 1;
            num[n++] = (char)(d < 10 ? '0' + d : 'a' + d - 10);
        }
    }
    while (prefix[pos] && pos < sizeof(buf) - 32) {
        buf[pos] = prefix[pos];
        pos++;
    }
    buf[pos++] = '0';
    buf[pos++] = 'x';
    for (i = 0; i < n && pos < sizeof(buf) - 2; i++) buf[pos++] = num[i];
    buf[pos++] = '\n';
    buf[pos] = '\0';
    cdl_log(buf);
}

static void cdl_log_name(const char *prefix, const char *name) {
    cdl_log(prefix);
    cdl_log(name ? name : "(nil)");
    cdl_log("\n");
}

/* ------------------------------------------------------------------ */
/* dlsym / PAC signing (snapshot.c / carender.c pattern)                */
/* ------------------------------------------------------------------ */

static void *cdl_sign_fn(void *p) {
    if (!p) return NULL;
#if defined(__aarch64__) && !defined(CADISPLAYLINK_HOST_TEST)
    uint64_t v = (uint64_t)p;
    __asm__ volatile(
        "xpaci %0\n"
        "paciza %0\n"
        : "+r"(v)
    );
    return (void *)v;
#else
    return p;
#endif
}

#if defined(__aarch64__) && !defined(CADISPLAYLINK_HOST_TEST)
static __attribute__((noinline)) void *cdl_gapis_call2(uint64_t slot, uint64_t div,
                                                       uint64_t arg1, uint64_t arg2) {
    uint64_t obj = *(volatile uint64_t *)CDL_GAPIS_ADDR;
    uint64_t vt;
    uint64_t obj_div;
    uint64_t slot_addr;
    uint64_t fn;
    uint64_t fn_div;
    if (!obj) return NULL;
    vt = *(volatile uint64_t *)obj;
    obj_div = (obj & 0x0000ffffffffffffULL) | (CDL_GAPIS_OBJ_DISC << 48);
    __asm__ volatile("autda %0, %1" : "+r"(vt) : "r"(obj_div));
    slot_addr = vt + slot * 8ULL;
    fn = *(volatile uint64_t *)slot_addr;
    fn_div = (slot_addr & 0x0000ffffffffffffULL) | (div << 48);

    register uint64_t x0 __asm__("x0") = obj;
    register uint64_t x1 __asm__("x1") = arg1;
    register uint64_t x2 __asm__("x2") = arg2;
    register uint64_t x16 __asm__("x16") = fn;
    register uint64_t x17 __asm__("x17") = fn_div;
    __asm__ volatile(
        "blraa x16, x17"
        : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x16), "+r"(x17)
        :
        : "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11",
          "x12", "x13", "x14", "x15", "x30",
          "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7",
          "v16", "v17", "v18", "v19", "v20", "v21", "v22", "v23",
          "v24", "v25", "v26", "v27", "v28", "v29", "v30", "v31",
          "cc", "memory"
    );
    return (void *)x0;
}
#endif

static void *cdl_dlsym(const char *name) {
    if (!name) return NULL;
#ifdef CADISPLAYLINK_HOST_TEST
    if (g_cdl_ops && g_cdl_ops->dlsym_fn) return g_cdl_ops->dlsym_fn(name);
    return NULL;
#elif defined(__aarch64__)
    return cdl_gapis_call2(CDL_SLOT_DLSYM, CDL_DIV_DLSYM,
                           (uint64_t)(intptr_t)-2 /* RTLD_DEFAULT */, (uint64_t)name);
#else
    return NULL;
#endif
}

static const char *cdl_getenv(const char *name) {
    if (!name) return NULL;
#ifdef CADISPLAYLINK_HOST_TEST
    if (g_cdl_ops && g_cdl_ops->getenv_fn) return g_cdl_ops->getenv_fn(name);
    return NULL;
#elif defined(__aarch64__)
    return lsk_getenv(name);
#else
    return NULL;
#endif
}

/* ------------------------------------------------------------------ */
/* Clocks: FRAME_DONE ns (CLOCK_MONOTONIC) to mach_absolute_time ns     */
/* Both clocks count from boot; the offset between them is constant,    */
/* so it is measured once, lazily, on the first tick.                   */
/* ------------------------------------------------------------------ */

typedef struct {
    int64_t tv_sec;
    int64_t tv_nsec;
} cdl_timespec_t;

typedef struct {
    uint32_t numer;
    uint32_t denom;
} cdl_timebase_t;

static int64_t cdl_mono_ns(void) {
#ifdef CADISPLAYLINK_HOST_TEST
    if (g_cdl_ops && g_cdl_ops->clock_mono_ns_fn) return g_cdl_ops->clock_mono_ns_fn();
    return 0;
#elif defined(__aarch64__)
    cdl_timespec_t ts;
    ts.tv_sec = 0;
    ts.tv_nsec = 0;
    if (lsk_clock_gettime(1 /* CLOCK_MONOTONIC */, &ts) != 0) return 0;
    return ts.tv_sec * 1000000000LL + ts.tv_nsec;
#else
    return 0;
#endif
}

static uint64_t cdl_mach_ticks(void) {
#ifdef CADISPLAYLINK_HOST_TEST
    if (g_cdl_ops && g_cdl_ops->mach_ticks_fn) return g_cdl_ops->mach_ticks_fn();
    return 0;
#elif defined(__aarch64__)
    return lsk_mach_absolute_time();
#else
    return 0;
#endif
}

static void cdl_mach_timebase(uint32_t *numer, uint32_t *denom) {
#ifdef CADISPLAYLINK_HOST_TEST
    if (g_cdl_ops && g_cdl_ops->mach_timebase_fn) {
        g_cdl_ops->mach_timebase_fn(numer, denom);
        return;
    }
    if (numer) *numer = 0;
    if (denom) *denom = 0;
#elif defined(__aarch64__)
    cdl_timebase_t tb;
    tb.numer = 0;
    tb.denom = 0;
    if (lsk_mach_timebase_info(&tb) != 0) {
        if (numer) *numer = 0;
        if (denom) *denom = 0;
        return;
    }
    if (numer) *numer = tb.numer;
    if (denom) *denom = tb.denom;
#else
    if (numer) *numer = 0;
    if (denom) *denom = 0;
#endif
}

static int64_t cdl_clock_offset_ns(void) {
    uint32_t numer = 0, denom = 0;
    uint64_t ticks;
    int64_t mach_ns, mono_ns;
    if (g_cdl_clock_offset_valid) return g_cdl_clock_offset_ns;
    cdl_mach_timebase(&numer, &denom);
    if (numer == 0 || denom == 0) {
        g_cdl_clock_offset_ns = 0;
        g_cdl_clock_offset_valid = 1;
        return 0;
    }
    ticks = cdl_mach_ticks();
    mach_ns = (int64_t)((ticks * (uint64_t)numer) / denom);
    mono_ns = cdl_mono_ns();
    g_cdl_clock_offset_ns = mach_ns - mono_ns;
    g_cdl_clock_offset_valid = 1;
    return g_cdl_clock_offset_ns;
}

/* Read the Mach clock directly, in ns. CACurrentMediaTime (23G90
 * 0x183f7ab58) is mach_absolute_time() * timebase, and -[UIScrollView
 * _startTimer:] stamps _lastUpdateTime with it (0x18974e394). Deriving
 * tick time from CLOCK_MONOTONIC + a once-measured offset lets an
 * NTP-slewed or suspend-adjusted monotonic clock drift behind that stamp;
 * _smoothScrollSyncWithUpdateTime: then sees elapsed < 1 ms (0x18974ee20)
 * and never steps. Fall back to the offset only without a timebase. */
int64_t cadisplay_mach_ns(uint64_t ticks, uint32_t numer, uint32_t denom) {
    if (!numer || !denom) return -1;
    uint64_t q = ticks / denom, r = ticks % denom, hi;
    if (__builtin_mul_overflow(q, (uint64_t)numer, &hi) || hi > (uint64_t)INT64_MAX) return -1;
    hi += (r * (uint64_t)numer) / denom;
    return hi > (uint64_t)INT64_MAX ? -1 : (int64_t)hi;
}

static int64_t cdl_now_ns(void) {
    uint32_t numer = 0, denom = 0;
    cdl_mach_timebase(&numer, &denom);
    int64_t ns = cadisplay_mach_ns(cdl_mach_ticks(), numer, denom);
    return ns > 0 ? ns : cdl_mono_ns() + cdl_clock_offset_ns();
}

static uint32_t cdl_refresh_hz(void) {
    return g_inited ? g_refresh_hz : CADISPLAY_REFRESH_HZ;
}

/* ------------------------------------------------------------------ */
/* Registry                                                             */
/* ------------------------------------------------------------------ */

static void *cdl_sel(const char *name);

static inline void cdl_spin_pause(void) {
#if defined(__aarch64__)
    __asm__ volatile("yield");
#elif defined(__x86_64__) || defined(__i386__)
    __asm__ volatile("pause");
#endif
}

static void cdl_reg_lock(void) {
    lsk_kenter();
    while (__atomic_exchange_n(&g_cdl_lock, 1, __ATOMIC_ACQUIRE)) {
        while (__atomic_load_n(&g_cdl_lock, __ATOMIC_RELAXED)) cdl_spin_pause();
    }
}

static void cdl_reg_unlock(void) {
    __atomic_store_n(&g_cdl_lock, 0, __ATOMIC_RELEASE);
    lsk_kexit();
}

static void cdl_cf_lock(uint32_t idx) {
    while (__atomic_exchange_n(&g_cdl_cf_locks[idx], 1, __ATOMIC_ACQUIRE)) {
        while (__atomic_load_n(&g_cdl_cf_locks[idx], __ATOMIC_RELAXED)) cdl_spin_pause();
    }
}

static void cdl_cf_unlock(uint32_t idx) {
    __atomic_store_n(&g_cdl_cf_locks[idx], 0, __ATOMIC_RELEASE);
}

static int cdl_mode_equal(void *a, void *b) {
    if (a == b) return 1;
    if (!a || !b) return 0;
    if (cdl_p_cf_equal) return cdl_p_cf_equal(a, b) ? 1 : 0;
    return 0;
}

static int cdl_find_reg_locked(const cdl_rec_t *r, void *loop_key, void *mode) {
    for (uint32_t k = 0; k < r->reg_count; k++) {
        if (r->regs[k].loop_key == loop_key && cdl_mode_equal(r->regs[k].mode, mode))
            return (int)k;
    }
    return -1;
}

static void cdl_reg_targets_locked(const cdl_rec_t *r, int *has_cf_out, int *has_main_out) {
    int has_cf = 0;
    int has_main = 0;
    for (uint32_t k = 0; k < r->reg_count; k++) {
        if (r->regs[k].is_cf) has_cf = 1;
        else has_main = 1;
    }
    if (has_cf && (!r->cf_src || !r->cf_rl)) has_cf = 0;
    *has_cf_out = has_cf;
    *has_main_out = has_main;
}

/* 1 when the link was signalled on its own run loop, 0 otherwise. */
static int cdl_cf_signal(uint32_t idx, uint32_t gen) {
    int done = 0;
    cdl_rec_t *r = &g_cdl_links[idx];
    if (!__atomic_load_n(&r->cf_src, __ATOMIC_ACQUIRE)) return 0;
    cdl_cf_lock(idx);
    if (r->cf_src && r->cf_rl && r->cf_gen == gen) {
        cdl_p_cf_source_signal(r->cf_src);
        cdl_p_cf_wakeup(r->cf_rl);
        done = 1;
    }
    cdl_cf_unlock(idx);
    return done;
}

static void cdl_remove_cf_modes(void *cf_rl, void *cf_src,
                                void *const *modes, const int *is_cf, uint32_t nregs) {
    if (!cf_rl || !cf_src) return;
    void *removed[CDL_MAX_REGS];
    uint32_t nrem = 0;
    for (uint32_t k = 0; k < nregs; k++) {
        if (!is_cf[k]) continue;
        void *cf_mode = modes[k] ? modes[k] : g_cdl_cf_common_modes;
        if (!cf_mode) continue;
        int seen = 0;
        for (uint32_t j = 0; j < nrem; j++) {
            if (cdl_mode_equal(removed[j], cf_mode)) {
                seen = 1;
                break;
            }
        }
        if (seen) continue;
        removed[nrem++] = cf_mode;
        cdl_p_cf_remove_source(cf_rl, cf_src, cf_mode);
    }
}

static void cdl_reset_all(void) {
    uint32_t i;
    for (i = 0; i < CADISPLAYLINK_MAX_LINKS; i++) {
        void *link = NULL;
        void *target = NULL;
        void *cf_src = NULL;
        void *cf_rl = NULL;
        void *modes[CDL_MAX_REGS];
        int is_cf[CDL_MAX_REGS];
        uint32_t nregs = 0;
        int was_valid = 0;
        int release_link = 0;

        cdl_cf_lock(i);
        cdl_reg_lock();
        cdl_rec_t *r = &g_cdl_links[i];
        uint64_t bit = 1ULL << i;
        uint64_t prev = __atomic_fetch_and(&g_cdl_added_mask, ~bit, __ATOMIC_ACQ_REL);
        was_valid = r->valid;
        link = r->link;
        target = r->target;
        release_link = (prev & bit) && link != NULL;
        cf_src = r->cf_src;
        cf_rl = r->cf_rl;
        nregs = r->reg_count;
        for (uint32_t k = 0; k < nregs && k < CDL_MAX_REGS; k++) {
            modes[k] = r->regs[k].mode;
            is_cf[k] = r->regs[k].is_cf;
        }
        r->valid = 0;
        r->invalidated = 0;
        r->paused = 0;
        r->link = NULL;
        r->target = NULL;
        r->selector = NULL;
        r->display = NULL;
        r->reg_count = 0;
        __atomic_store_n(&r->cf_src, NULL, __ATOMIC_RELEASE);
        r->cf_rl = NULL;
        r->cf_gen = 0;
        cdl_reg_unlock();

        if (cf_src) {
            cdl_remove_cf_modes(cf_rl, cf_src, modes, is_cf, nregs);
            cdl_p_cf_source_invalidate(cf_src);
        }
        cdl_cf_unlock(i);

        if (cf_src) cdl_p_cf_release(cf_src);
        if (cf_rl) cdl_p_cf_release(cf_rl);
        if (g_cdl_trace && was_valid)
            cdl_log_ptr("[cadisplay] registry reset link=", link);
        for (uint32_t k = 0; k < nregs && k < CDL_MAX_REGS; k++) {
            if (modes[k] && cdl_p_release) cdl_p_release(modes[k]);
        }
        if (target && cdl_p_release) cdl_p_release(target);
        if (release_link && cdl_p_release) cdl_p_release(link);
    }
}

static int cdl_find_free_locked(void) {
    uint32_t i;
    for (i = 0; i < CADISPLAYLINK_MAX_LINKS; i++) {
        if (!g_cdl_links[i].valid) return (int)i;
    }
    return -1;
}

static int cdl_find_by_link_locked(void *link) {
    uint32_t i;
    if (!link) return -1;
    for (i = 0; i < CADISPLAYLINK_MAX_LINKS; i++) {
        if (g_cdl_links[i].valid && g_cdl_links[i].link == link) return (int)i;
    }
    return -1;
}

/* Rate divisor for a preferred rate: the actual rate is always a
 * factor of the 60 Hz maximum (60 -> 1, 30 -> 2, 20 -> 3, 15 -> 4,
 * 10 -> 6). fps <= 0 means maximum rate. Non-factor rates round
 * up to the next divisor (24 fps -> divisor 3, i.e. 20 Hz). */
static uint32_t cdl_divisor_for_fps(long fps) {
    uint32_t d;
    if (fps <= 0) return 1;
    if (fps >= 60) return 1;
    d = (uint32_t)((60 + fps - 1) / fps);
    if (d < 1) d = 1;
    if (d > 60) d = 60;
    return d;
}

/* Prefer the fastest supported rate at or below the requested rate (or
 * maximum when unspecified). If that undershoots the minimum, the adjacent
 * faster rate is either in range or the only other nearest candidate. */
static uint32_t cdl_divisor_for_range(float min_r, float max_r, float pref) {
    float target = pref > 0.0f ? pref : max_r;
    uint32_t d = 1;
    while (d < 60 && 60.0f / (float)d > target) d++;
    if (d > 1 && (60.0f / (float)d) < min_r) {
        float under = min_r - (60.0f / (float)d);
        float over = (60.0f / (float)(d - 1)) - max_r;
        if (over <= under) d -= 1;
    }
    return d;
}

static void *cdl_alloc_link(void) {
    if (!g_cdl_link_class || !cdl_p_class_createInstance) return NULL;
    return cdl_p_class_createInstance(g_cdl_link_class, 0);
}

static void *cdl_create_link(void *display, void *target, void *selector,
                             void *factory, void *caller) {
    int idx;
    void *link;
    void *retained_target;
    cdl_rec_t *r;
    uint32_t gen;
    if (!g_cdl_hooks_installed) {
        if (g_cdl_trace)
            cdl_log_ptr("[cadisplay] factory before install completed, caller=", caller);
        return NULL;
    }
    /* Reserve a free slot atomically before invoking ObjC allocation so two
     * concurrent factories never claim the same slot. */
    cdl_reg_lock();
    idx = cdl_find_free_locked();
    if (idx < 0) {
        cdl_reg_unlock();
        cdl_log("[cadisplay] link table full, returning nil\n");
        return NULL;
    }
    r = &g_cdl_links[idx];
    memset(r, 0, sizeof(*r));
    gen = ++g_cdl_generation;
    if (gen == 0) gen = ++g_cdl_generation;
    r->generation = gen;
    r->valid = 1;
    r->invalidated = 1; /* stays unrunnable until link initialization finishes */
    cdl_reg_unlock();

    link = cdl_alloc_link();
    if (!link) {
        cdl_reg_lock();
        if (r->valid && r->generation == gen) {
            r->valid = 0;
            r->invalidated = 0;
        }
        cdl_reg_unlock();
        cdl_log("[cadisplay] link alloc failed, returning nil\n");
        return NULL;
    }
    retained_target = target ? cdl_p_retain(target) : NULL;

    cdl_reg_lock();
    if (!r->valid || r->generation != gen) {
        /* Registry was reset while allocation was in flight. */
        cdl_reg_unlock();
        if (retained_target) cdl_p_release(retained_target);
        cdl_p_release(link);
        return NULL;
    }
    r->link = link;
    r->target = retained_target;
    r->selector = selector;
    r->display = display;
    r->preferred_fps = 0;
    r->divisor = 1;
    r->duration_ns = 1000000000LL / 60;
    r->rate_min = 30.0f;
    r->rate_max = 60.0f;
    r->rate_pref = 60.0f;
    r->invalidated = 0;
    g_cdl_created++;
    if (!display) {
        /* The provably-crashing case: a nil display is what the
         * real factory dereferences at +84. A non-nil display with
         * a NULL backing is the same fault but cannot be told apart
         * from a healthy display here, so this counter is a lower
         * bound on the faults avoided. */
        g_cdl_faults_avoided++;
    }
    cdl_reg_unlock();

    if (g_cdl_trace) {
        cdl_log_name("[cadisplay] factory=", factory ? cdl_p_sel_getName(factory) : NULL);
        cdl_log_ptr("[cadisplay] factory caller=", caller);
        cdl_log_ptr("[cadisplay] created link=", link);
        if (cdl_p_object_getClassName && target)
            cdl_log_name("[cadisplay] target class=", cdl_p_object_getClassName(target));
    }
    if (cdl_p_sel_getName && selector) {
        const char *sn = cdl_p_sel_getName(selector);
        if (sn) {
            cdl_log("[cadisplay] link selector: ");
            cdl_log(sn);
            cdl_log("\n");
        }
    }
    if (!display) {
        cdl_log_ptr("[cadisplay] link created, display=nil (fault avoided) target=", target);
    } else {
        cdl_log_ptr("[cadisplay] link created target=", target);
    }
    /* Factory methods (+displayLinkWith...) return a +0 autoreleased object;
     * class_createInstance returns +1, so balance it or ARC leaks every link
     * and dealloc never frees the registry slot. */
    if (cdl_p_autorelease) link = cdl_p_autorelease(link);
    return link;
}

/* ------------------------------------------------------------------ */
/* Firing                                                               */
/* ------------------------------------------------------------------ */

static int cdl_runnable_locked(uint32_t index) {
    const cdl_rec_t *r = &g_cdl_links[index];
    uint64_t added = __atomic_load_n(&g_cdl_added_mask, __ATOMIC_ACQUIRE);
    return (added & (1ULL << index)) && r->valid && !r->invalidated && !r->paused;
}

static void *cdl_fire_context_raw(uint32_t generation, uint32_t index) {
    return (void *)(uintptr_t)(((uint64_t)generation << 8) | index);
}

static double cdl_model_time_probe(int *enabled);

/* Always on, bounded: the first fires of each scroll deceleration link
 * show whether the tick clock and the model time UIKit reads advance. */
static void cdl_note_scroll_fire(uint64_t fire_count, int64_t timestamp_ns, void *selector) {
    static int budget = 48;
    if (__atomic_load_n(&budget, __ATOMIC_RELAXED) <= 0 || fire_count >= 3 || !cdl_p_sel_getName) return;
    const char *name = cdl_p_sel_getName(selector);
    const char *want = "_smoothScrollDisplayLink:";
    int i = 0;
    while (name && name[i] && name[i] == want[i]) i++;
    if (!name || name[i] || want[i]) return;
    if (__atomic_fetch_sub(&budget, 3, __ATOMIC_RELAXED) <= 0) return;
    int enabled = -1;
    double model = cdl_model_time_probe(&enabled);
    cdl_log_u64("[cadisplay] scroll fire n=", fire_count);
    cdl_log_u64("[cadisplay] scroll fire ts_us=", (uint64_t)(timestamp_ns / 1000));
    cdl_log_u64(enabled == 1 ? "[cadisplay] scroll fire model_us(update-cycle)=" :
                enabled == 0 ? "[cadisplay] scroll fire model_us(link-timestamp)=" :
                               "[cadisplay] scroll fire model_us(unpinned)=",
                model > 0.0 ? (uint64_t)(model * 1e6) : 0);
}

/* The main run loop's current mode, retained, or NULL when unknown. */
static void *cdl_main_mode_copy(void) {
    if (!g_cdl_mode_gate) return NULL;
    void *rl = cdl_p_cf_get_main();
    return rl ? cdl_p_cf_copy_current_mode(rl) : NULL;
}

/* A main-queue turn runs in whatever mode the main run loop is in. A link
 * added for specific main-loop modes fires only in one of them; common
 * modes (or no mode) fire in every mode that services the main queue. */
static int cdl_main_mode_ok_locked(const cdl_rec_t *r, void *cur) {
    int main_regs = 0;
    if (!cur) return 1;
    for (uint32_t k = 0; k < r->reg_count; k++) {
        const cdl_reg_t *g = &r->regs[k];
        if (g->is_cf) continue;
        if (g->loop_key) return 1; /* another loop delivered on main: no mode to honor */
        main_regs = 1;
        if (!g->mode || cdl_mode_equal(g->mode, g_cdl_cf_common_modes) ||
            cdl_mode_equal(g->mode, cur))
            return 1;
    }
    return !main_regs;
}

enum { CDL_DEST_MAIN, CDL_DEST_CF };

static void cdl_fire(void *ctx, int dest, void *cur_mode) {
    uintptr_t v = (uintptr_t)ctx;
    int index = (int)(v & 0xffu);
    uint32_t gen = (uint32_t)(v >> 8);
    void *target = NULL;
    void *selector = NULL;
    void *link = NULL;
    int trace_first = 0;
    uint64_t fire_count = 0;
    int64_t ts_ns = 0;

    if (index < 0 || index >= (int)CADISPLAYLINK_MAX_LINKS) {
        __atomic_fetch_add(&g_cdl_dropped, 1, __ATOMIC_RELAXED);
        return;
    }
    /* Generation check and strong target/link retention are atomic under
     * g_cdl_lock so a concurrent invalidate or slot reuse can never release
     * target/link between the check and retain. Always unlock BEFORE invoking
     * objc_msgSend or releasing objects. */
    cdl_reg_lock();
    cdl_rec_t *r = &g_cdl_links[index];
    if (dest == CDL_DEST_MAIN && r->generation == gen) r->main_pending = 0;
    if (!cdl_runnable_locked((uint32_t)index) || r->generation != gen ||
        !r->target || !r->link || !r->selector || !cdl_p_msgsend3) {
        cdl_reg_unlock();
        __atomic_fetch_add(&g_cdl_dropped, 1, __ATOMIC_RELAXED);
        return;
    }
    if (dest == CDL_DEST_MAIN && !cdl_main_mode_ok_locked(r, cur_mode)) {
        cdl_reg_unlock();
        __atomic_fetch_add(&g_cdl_mode_skipped, 1, __ATOMIC_RELAXED);
        return;
    }
    target = cdl_p_retain(r->target);
    link = cdl_p_retain(r->link);
    selector = r->selector;
    fire_count = r->fire_count;
    if (dest == CDL_DEST_MAIN) {
        r->timestamp_ns = r->main_slot_ns;
        r->target_timestamp_ns = r->main_target_ns;
    } else {
        r->timestamp_ns = r->cf_slot_ns;
        r->target_timestamp_ns = r->cf_target_ns;
    }
    ts_ns = r->timestamp_ns;
    trace_first = g_cdl_trace && !fire_count;
    r->fire_count = fire_count + 1;
    cdl_reg_unlock();

    cdl_note_scroll_fire(fire_count, ts_ns, selector);
    if (trace_first) cdl_log_ptr("[cadisplay] first callback entering link=", link);
    cdl_p_msgsend3(target, selector, link);
    if (trace_first) cdl_log_ptr("[cadisplay] first callback returned link=", link);
    cdl_p_release(link);
    cdl_p_release(target);
    if (__atomic_fetch_add(&g_cdl_fired, 1, __ATOMIC_RELAXED) == 0) {
        cdl_log("[cadisplay] first display-link callback returned: ");
        cdl_log(cdl_p_sel_getName(selector));
        cdl_log("\n");
    }
}

/* Main-queue delivery queued by the vsync engine. */
static void cdl_fire_async(void *ctx) {
    void *mode = cdl_main_mode_copy();
    cdl_fire(ctx, CDL_DEST_MAIN, mode);
    if (mode) cdl_p_cf_release(mode);
}

/* CFRunLoopSource perform on the link's own (non-main) run loop. */
static void cdl_fire_cf(void *ctx) {
    cdl_fire(ctx, CDL_DEST_CF, NULL);
}

static void cdl_note_tick(int64_t ts_ns) {
    uint32_t i;
    uint64_t ticks = __atomic_add_fetch(&g_cdl_ticks, 1, __ATOMIC_RELAXED);
    ag_note_display_tick(ts_ns);
    if (ticks - __atomic_load_n(&g_cdl_summary_at, __ATOMIC_RELAXED) >= 600) {
        uint32_t live = 0;
        int emit = 0;
        cdl_reg_lock();
        if (ticks - g_cdl_summary_at >= 600) {
            for (i = 0; i < CADISPLAYLINK_MAX_LINKS; i++) {
                if (g_cdl_links[i].valid && !g_cdl_links[i].invalidated) live++;
            }
            g_cdl_summary_at = ticks;
            emit = 1;
        }
        cdl_reg_unlock();
        if (emit) {
            cdl_log_u64("[cadisplay] links live=", live);
            cdl_log_u64("[cadisplay] links fired=", __atomic_load_n(&g_cdl_fired, __ATOMIC_RELAXED));
            cdl_log_u64("[cadisplay] links dropped=", __atomic_load_n(&g_cdl_dropped, __ATOMIC_RELAXED));
            cdl_log_u64("[cadisplay] links mode-skipped=", __atomic_load_n(&g_cdl_mode_skipped, __ATOMIC_RELAXED));
        }
    }
}

/* 23G90 -[UIScrollView _smoothScrollDisplayLink:] (0x18974e9dc..0x18974ea04)
 * reads __currentModelMediaTime (0x1ecd52658) instead of link.timestamp
 * when _UIUpdateCycleEnabled() is set. Only _UIUpdateSetCurrentTiming
 * writes it, from a CA display timing target that a nil display never has,
 * so it stays 0: deceleration and rubber-band bounce never advance and the
 * scroll view stays parked in overscroll. Publish our tick time there. */
#define CDL_UPDATE_CYCLE_ONCE_ADDR   0x1ecd4ec30ULL
#define CDL_UPDATE_CYCLE_ENABLED_ADDR 0x1ecd4ec20ULL
#define CDL_MODEL_MEDIA_TIME_ADDR    0x1ecd52658ULL

/* 23G90 libdispatch dispatch_once_f (0x1be011528) uses the quiescent
 * counter: _dispatch_once_callout (0x1be011590) stores
 * (COMM_PAGE_CPU_QUIESCENT_COUNTER << 2) | 2 when the block returns, and the
 * fast path only rewrites it to -1 once the counter has advanced by 4
 * generations. ioswine's commpage keeps the counter at 0 (loader/commpage.c),
 * so a completed token stays 2 forever. Both forms mean the block ran. */
int cadisplay_once_token_done(long token) {
    return token == -1L || ((unsigned long)token & 3UL) == 2UL;
}

int cadisplay_publish_model_time(volatile double *slot, double now_s) {
    if (!slot || !(now_s > 0.0) || now_s > 1e15) return 0;
    if (!(*slot < now_s)) return 0;
    *slot = now_s;
    return 1;
}

static double cdl_model_time_probe(int *enabled) {
#if !defined(CADISPLAYLINK_HOST_TEST) && defined(__aarch64__)
    static const uint8_t uuid[16] = {
        0xf2, 0x16, 0xd3, 0xf4, 0x70, 0x64, 0x33, 0x59,
        0x88, 0x40, 0x41, 0xc1, 0xd1, 0xa2, 0xa7, 0x2e,
    };
    if (__builtin_memcmp((const void *)0x180000058ULL, uuid, sizeof(uuid)) != 0) return -1.0;
    *enabled = cadisplay_once_token_done(*(volatile long *)CDL_UPDATE_CYCLE_ONCE_ADDR) &&
               (*(volatile uint8_t *)CDL_UPDATE_CYCLE_ENABLED_ADDR & 1);
    return *(volatile double *)CDL_MODEL_MEDIA_TIME_ADDR;
#else
    (void)enabled;
    return -1.0;
#endif
}

static void cdl_sync_model_time(int64_t ts_ns) {
#if !defined(CADISPLAYLINK_HOST_TEST) && defined(__aarch64__)
    static int pinned = -1;
    if (pinned < 0) {
        static const uint8_t uuid[16] = {
            0xf2, 0x16, 0xd3, 0xf4, 0x70, 0x64, 0x33, 0x59,
            0x88, 0x40, 0x41, 0xc1, 0xd1, 0xa2, 0xa7, 0x2e,
        };
        pinned = __builtin_memcmp((const void *)0x180000058ULL, uuid, sizeof(uuid)) == 0;
    }
    if (!pinned) return;
    if (!cadisplay_once_token_done(*(volatile long *)CDL_UPDATE_CYCLE_ONCE_ADDR)) return;
    if (!(*(volatile uint8_t *)CDL_UPDATE_CYCLE_ENABLED_ADDR & 1)) return;
    if (cadisplay_publish_model_time((volatile double *)CDL_MODEL_MEDIA_TIME_ADDR,
                                     (double)ts_ns * 1e-9) && g_cdl_trace) {
        static int logged;
        if (!logged) {
            logged = 1;
            cdl_log("[cadisplay] update-cycle model time driven by display-link ticks\n");
        }
    }
#else
    (void)ts_ns;
#endif
}

#ifdef CADISPLAYLINK_HOST_TEST
uint64_t g_cdl_test_model_publishes;
#endif

/* 090: a tap-started push/present/dismiss runs with no scroll link alive.
 * Advance the update-cycle clock on every main-thread pump turn and input
 * delivery, not only when some link happens to fire. */
void lsk_cadisplay_publish_model_time_now(void) {
#ifdef CADISPLAYLINK_HOST_TEST
    g_cdl_test_model_publishes++;
#endif
    cdl_sync_model_time(cdl_now_ns());
}

/* Diagnostics: UIKit's update-cycle model time in seconds; -1 unpinned cache,
 * -2 update cycle disabled. */
double lsk_cadisplay_model_time(void) {
    int enabled = -1;
    double model = cdl_model_time_probe(&enabled);
    return enabled == 1 ? model : enabled == 0 ? -2.0 : -1.0;
}

typedef struct {
    uint32_t index;
    uint32_t gen;
    int has_cf;
    int post_main;
} cdl_fire_item_t;

/* Engine vsync: every due link gets this slot. A main callback that is
 * still queued is not queued again; when main drains it, it reads the
 * newest slot (one callback per drain, like a CADisplayLink whose run
 * loop was busy), never a backlog replaying one stale timestamp. */
void lsk_cadisplay_vsync_tick(uint64_t now_ns) {
    int64_t period_ns = 1000000000LL / (int64_t)cdl_refresh_hz();
    int64_t ts_ns = (int64_t)now_ns + cdl_clock_offset_ns();
    cdl_fire_item_t batch[CADISPLAYLINK_MAX_LINKS];
    uint32_t n = 0;
    cdl_note_tick(ts_ns);
    cdl_sync_model_time(ts_ns);
    cdl_reg_lock();
    for (uint32_t i = 0; i < CADISPLAYLINK_MAX_LINKS; i++) {
        cdl_rec_t *r = &g_cdl_links[i];
        if (!cdl_runnable_locked(i)) continue;
        r->tick_count++;
        if ((r->tick_count % r->divisor) != 0) continue;
        int64_t target_ns = ts_ns + (int64_t)r->divisor * period_ns;
        int has_cf = 0, has_main = 0;
        cdl_reg_targets_locked(r, &has_cf, &has_main);
        if (!has_cf && !has_main) has_main = 1;
        if (has_cf) {
            r->cf_slot_ns = ts_ns;
            r->cf_target_ns = target_ns;
        }
        int post_main = 0;
        if (has_main) {
            r->main_slot_ns = ts_ns;
            r->main_target_ns = target_ns;
            post_main = !r->main_pending;
            r->main_pending = 1;
        }
        if (!has_cf && !post_main) continue;
        batch[n].index = i;
        batch[n].gen = r->generation;
        batch[n].has_cf = has_cf;
        batch[n].post_main = post_main;
        n++;
    }
    cdl_reg_unlock();
    for (uint32_t i = 0; i < n; i++) {
        if (batch[i].has_cf) {
            (void)cdl_cf_signal(batch[i].index, batch[i].gen);
        }
        if (batch[i].post_main) {
            if (!cdl_p_dispatch_async_f || !g_cdl_main_queue) {
                cdl_reg_lock();
                if (g_cdl_links[batch[i].index].generation == batch[i].gen)
                    g_cdl_links[batch[i].index].main_pending = 0;
                cdl_reg_unlock();
                __atomic_fetch_add(&g_cdl_dropped, 1, __ATOMIC_RELAXED);
            } else {
                void *ctx = cdl_fire_context_raw(batch[i].gen, batch[i].index);
                cdl_p_dispatch_async_f(g_cdl_main_queue, ctx, cdl_fire_async);
            }
        }
    }
}

/* Pump pacing shared by both destinations. When the pump period is already
 * at least the link's period (e.g. a 60 Hz link on the 60 Hz monotonic
 * pump), every pump slot is a full refresh slot: never drop a tick because
 * wakeup/dispatch jitter or recovery from a >16.67 ms render made the gap
 * slightly shorter than min_ns. Throttle only sub-rate links
 * (min_ns > pump_ns), with jitter slack strictly below one pump step so
 * exact-multiple rates (30/20 Hz on 60 Hz) keep steady cadence. Returns
 * the target interval, or 0 when the link is not due in this slot. */
static int64_t cdl_pump_due_locked(const cdl_rec_t *r, int64_t last_ns, int64_t ts_ns,
                                   int64_t pump_ns) {
    int64_t min_ns = r->duration_ns * r->divisor;
    if (last_ns && min_ns > pump_ns) {
        int64_t rem = min_ns % pump_ns;
        int64_t slack = rem ? rem / 2 : pump_ns / 4;
        if (ts_ns - last_ns < min_ns - slack) return 0;
    }
    /* First pump boundary at or after the requested link interval. */
    return ((min_ns - 1) / pump_ns + 1) * pump_ns;
}

/* Runs between main-queue jobs, outside layout, transaction flush and
 * capture. A slow main queue can miss many pump slots. Deliver at most
 * once per eligible link, stamped with the newest pump slot (the vsync
 * grid), not with the time main finally got here. */
static void cdl_snapshot_tick(void *ctx) {
    (void)ctx;
    int64_t ts_ns = __atomic_load_n(&g_cdl_pulse_ts, __ATOMIC_ACQUIRE);
    int64_t pump_ns = __atomic_load_n(&g_cdl_pulse_interval, __ATOMIC_RELAXED);
    void *fires[CADISPLAYLINK_MAX_LINKS];
    uint32_t n = 0;
    if (pump_ns <= 0) pump_ns = 1000000000LL / 60;
    /* Sample registrations here, not when the timer queued this turn. Visit
     * set bits in slot order; cdl_fire still checks each generation. */
    cdl_reg_lock();
    uint64_t registered = __atomic_load_n(&g_cdl_added_mask, __ATOMIC_ACQUIRE);
    for (; registered; registered &= registered - 1) {
        uint32_t i = (uint32_t)__builtin_ctzll(registered);
        cdl_rec_t *r = &g_cdl_links[i];
        if (!cdl_runnable_locked(i)) continue;
        int has_cf = 0, has_main = 0;
        cdl_reg_targets_locked(r, &has_cf, &has_main);
        if (!has_cf && !has_main) has_main = 1;
        if (!has_main) continue;
        int64_t interval = cdl_pump_due_locked(r, r->main_slot_ns, ts_ns, pump_ns);
        if (!interval) continue;
        r->main_slot_ns = ts_ns;
        r->main_target_ns = ts_ns + interval;
        fires[n++] = cdl_fire_context_raw(r->generation, i);
    }
    cdl_reg_unlock();
    if (n) {
        cdl_note_tick(ts_ns);
        cdl_sync_model_time(ts_ns);
    }
    /* Revalidate the batch: callbacks can pause/remove/invalidate other
     * links, or create replacements, while this turn is in progress. */
    void *mode = n ? cdl_main_mode_copy() : NULL;
    for (uint32_t i = 0; i < n; i++) cdl_fire(fires[i], CDL_DEST_MAIN, mode);
    if (mode) cdl_p_cf_release(mode);
    if (g_cdl_trace)
        __atomic_fetch_add(&g_cdl_trace_drained, 1, __ATOMIC_RELAXED);
    __atomic_store_n(&g_cdl_snapshot_pending, 0, __ATOMIC_RELEASE);
}

/* Pump thread. Links on another run loop (React Native's JS thread) are
 * signalled from here, so a busy main thread cannot hold them hostage;
 * main-loop links get at most one pending main-queue turn. slot_mono_ns is
 * the pump's CLOCK_MONOTONIC deadline for this pulse (0 = now); its Mach
 * time is derived from a fresh clock pair, so wake-up latency does not
 * leak into timestamps. */
void lsk_cadisplay_snapshot_pulse_at(uint64_t pump_interval_ns, uint64_t slot_mono_ns) {
    uint64_t added = __atomic_load_n(&g_cdl_added_mask, __ATOMIC_ACQUIRE);
    /* Sample even an empty registry: otherwise missing registration and a
     * timer which never reached this entry produce identical logs. */
    if (g_cdl_trace &&
        __atomic_fetch_add(&g_cdl_trace_pulses, 1, __ATOMIC_RELAXED) % 64 == 0) {
        cdl_log_u64("[cadisplay] snapshot pulse added mask=", added);
        cdl_log_u64("[cadisplay] snapshot pending=", __atomic_load_n(&g_cdl_snapshot_pending, __ATOMIC_ACQUIRE));
        cdl_log_u64("[cadisplay] snapshot link ticks drained=", __atomic_load_n(&g_cdl_trace_drained, __ATOMIC_RELAXED));
        cdl_trace_check_hooks();
    }
    if (!pump_interval_ns || !added) return;
    int64_t pump_ns = (int64_t)pump_interval_ns;
    int64_t ts_ns = cdl_now_ns();
    if (slot_mono_ns) {
        /* Snap to the newest slot on the pump's grid, even after a late wake. */
        int64_t late = cdl_mono_ns() - (int64_t)slot_mono_ns;
        if (late > 0) late %= pump_ns;
        if (late > 0 && late < ts_ns) ts_ns -= late;
    }
    /* Never step backwards: a late wake followed by an on-time one. */
    int64_t prev = __atomic_load_n(&g_cdl_pulse_ts, __ATOMIC_RELAXED);
    if (ts_ns < prev) ts_ns = prev;
    __atomic_store_n(&g_cdl_pulse_interval, pump_ns, __ATOMIC_RELAXED);
    __atomic_store_n(&g_cdl_pulse_ts, ts_ns, __ATOMIC_RELEASE);

    uint32_t cf_idx[CADISPLAYLINK_MAX_LINKS];
    uint32_t cf_gen[CADISPLAYLINK_MAX_LINKS];
    uint32_t n_cf = 0;
    int need_main = 0;
    cdl_reg_lock();
    uint64_t registered = __atomic_load_n(&g_cdl_added_mask, __ATOMIC_ACQUIRE);
    for (; registered; registered &= registered - 1) {
        uint32_t i = (uint32_t)__builtin_ctzll(registered);
        cdl_rec_t *r = &g_cdl_links[i];
        if (!cdl_runnable_locked(i)) continue;
        int has_cf = 0, has_main = 0;
        cdl_reg_targets_locked(r, &has_cf, &has_main);
        if (!has_cf && !has_main) has_main = 1;
        if (has_main) need_main = 1;
        if (!has_cf) continue;
        int64_t interval = cdl_pump_due_locked(r, r->cf_slot_ns, ts_ns, pump_ns);
        if (!interval) continue;
        r->cf_slot_ns = ts_ns;
        r->cf_target_ns = ts_ns + interval;
        cf_idx[n_cf] = i;
        cf_gen[n_cf] = r->generation;
        n_cf++;
    }
    cdl_reg_unlock();
    int signalled = 0;
    for (uint32_t i = 0; i < n_cf; i++) {
        if (cdl_cf_signal(cf_idx[i], cf_gen[i])) signalled = 1;
    }
    /* With main-loop links the main turn notes the tick; keep one writer. */
    if (signalled && !need_main) cdl_note_tick(ts_ns);
    if (!need_main) return;
    if (__atomic_exchange_n(&g_cdl_snapshot_pending, 1, __ATOMIC_ACQ_REL)) return;
    cdl_p_dispatch_async_f(g_cdl_main_queue, NULL, cdl_snapshot_tick);
}

void lsk_cadisplay_snapshot_pulse(uint64_t pump_interval_ns) {
    lsk_cadisplay_snapshot_pulse_at(pump_interval_ns, 0);
}

int lsk_cadisplay_has_display(void) {
    return g_inited ? 1 : 0;
}

int cadisplay_link_stats(cadisplay_link_stats_t *out) {
    uint32_t i;
    uint32_t live = 0;
    if (!out) return -1;
    cdl_reg_lock();
    for (i = 0; i < CADISPLAYLINK_MAX_LINKS; i++) {
        if (g_cdl_links[i].valid && !g_cdl_links[i].invalidated) live++;
    }
    out->links_created = g_cdl_created;
    out->links_live = live;
    out->faults_avoided = g_cdl_faults_avoided;
    cdl_reg_unlock();
    out->ticks = __atomic_load_n(&g_cdl_ticks, __ATOMIC_RELAXED);
    out->fired = __atomic_load_n(&g_cdl_fired, __ATOMIC_RELAXED);
    out->dropped = __atomic_load_n(&g_cdl_dropped, __ATOMIC_RELAXED);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Hook implementations (installed on CADisplayLink)                    */
/* ------------------------------------------------------------------ */

/* +displayLinkWithDisplay:target:selector: - the crashing entry.
 * The real implementation dereferences the display's NULL backing
 * at +84; this one never touches the display at all. */
static void *cdl_hook_factory_display(void *cls, void *sel, void *display,
                                      void *target, void *selector) {
    (void)cls;
    return cdl_create_link(display, target, selector, sel, __builtin_return_address(0));
}

/* +displayLinkWithTarget:selector: - the public entry. */
static void *cdl_hook_factory(void *cls, void *sel, void *target, void *selector) {
    (void)cls;
    return cdl_create_link(NULL, target, selector, sel, __builtin_return_address(0));
}

/* -init: never call the original (it may consult the display).
 * The object is already allocated; return it as-is. It has no
 * target, so it never fires; addToRunLoop on it is a no-op. */
static void *cdl_hook_init(void *self, void *sel) {
    (void)sel;
    return self;
}

static void cdl_trace_registration(void *self, void *sel, int idx, void *runloop,
                                   void *mode, void *caller) {
    void *(*send)(void *, void *) = (void *(*)(void *, void *))cdl_p_msgsend3;
    void *loop_class = cdl_p_objc_getClass("NSRunLoop");
    void *main_loop = loop_class ? send(loop_class, cdl_p_sel_registerName("mainRunLoop")) : NULL;
    cdl_log_name("[cadisplay] registration=", sel ? cdl_p_sel_getName(sel) : NULL);
    cdl_log_ptr(idx < 0 ? "[cadisplay] untracked link=" : "[cadisplay] tracked link=", self);
    cdl_log_ptr("[cadisplay] registration caller=", caller);
    cdl_log_ptr(runloop && runloop == main_loop ? "[cadisplay] main run loop=" : "[cadisplay] run loop=", runloop);
    cdl_log_name("[cadisplay] run loop mode=", mode ? send(mode, cdl_p_sel_registerName("UTF8String")) : NULL);
}

/* Resolve an NSRunLoop argument outside all locks into:
 *   *loop_key_out: NULL for main/nil loop, else CFRunLoopRef (or NSRunLoop*)
 *   *cf_rl_out:    non-NULL CFRunLoopRef only when non-main and CF is ready. */
static void cdl_resolve_runloop(void *runloop, void **loop_key_out, void **cf_rl_out) {
    *loop_key_out = NULL;
    *cf_rl_out = NULL;
    if (!runloop) return;
    void *(*send)(void *, void *) = (void *(*)(void *, void *))cdl_p_msgsend3;
    void *loop_class = cdl_p_objc_getClass ? cdl_p_objc_getClass("NSRunLoop") : NULL;
    void *main_loop = (loop_class && send) ? send(loop_class, cdl_sel("mainRunLoop")) : NULL;
    if (main_loop && runloop == main_loop) return;
    if (g_cdl_cf_ready && send && main_loop) {
        void *rl = send(runloop, cdl_sel("getCFRunLoop"));
        if (rl) {
            *loop_key_out = rl;
            *cf_rl_out = rl;
            return;
        }
    }
    *loop_key_out = runloop;
}

/* Append a unique (loop_key, mode) registration under g_cdl_lock. Retains
 * `self` when transitioning from 0 -> 1 registrations and retains non-NULL
 * `mode`. Caller must have verified r->valid && !r->invalidated. */
static void cdl_add_reg_locked(cdl_rec_t *r, uint32_t idx, void *self,
                               void *loop_key, void *mode, int is_cf) {
    if (r->reg_count >= CDL_MAX_REGS) return;
    if (cdl_find_reg_locked(r, loop_key, mode) >= 0) return;
    uint64_t bit = 1ULL << idx;
    if (r->reg_count == 0) {
        if (!(__atomic_load_n(&g_cdl_added_mask, __ATOMIC_ACQUIRE) & bit)) {
            cdl_p_retain(self);
            __atomic_fetch_or(&g_cdl_added_mask, bit, __ATOMIC_ACQ_REL);
        }
    }
    void *retained_mode = mode ? cdl_p_retain(mode) : NULL;
    r->regs[r->reg_count].loop_key = loop_key;
    r->regs[r->reg_count].mode = retained_mode;
    r->regs[r->reg_count].is_cf = is_cf;
    r->reg_count++;
}

static void cdl_hook_add_to_runloop(void *self, void *sel, void *runloop, void *mode) {
    void *loop_key = NULL;
    void *cf_rl = NULL;
    int idx;
    uint32_t gen;

    /* Resolve ObjC NSRunLoop / CFRunLoop outside all locks. */
    cdl_resolve_runloop(runloop, &loop_key, &cf_rl);

    cdl_reg_lock();
    idx = cdl_find_by_link_locked(self);
    if (idx < 0 || g_cdl_links[idx].invalidated) {
        cdl_reg_unlock();
        if (g_cdl_trace)
            cdl_trace_registration(self, sel, idx, runloop, mode, __builtin_return_address(0));
        return;
    }
    gen = g_cdl_links[idx].generation;
    if (!cf_rl) {
        cdl_add_reg_locked(&g_cdl_links[idx], (uint32_t)idx, self, loop_key, mode, 0);
        cdl_reg_unlock();
        if (g_cdl_trace)
            cdl_trace_registration(self, sel, idx, runloop, mode, __builtin_return_address(0));
        return;
    }
    cdl_reg_unlock();

    if (g_cdl_trace)
        cdl_trace_registration(self, sel, idx, runloop, mode, __builtin_return_address(0));

    /* Non-main run loop (React Native JS thread): acquire per-slot cf_lock
     * BEFORE g_cdl_lock so CFRunLoopAddSource completes before r->cf_src is
     * published and never races with concurrent remove/invalidate/detach. */
    void *cf_mode = mode ? mode : g_cdl_cf_common_modes;
    int logged_new = 0;
    cdl_cf_lock((uint32_t)idx);
    cdl_reg_lock();
    cdl_rec_t *r = &g_cdl_links[idx];
    if (!r->valid || r->invalidated || r->link != self || r->generation != gen ||
        r->reg_count >= CDL_MAX_REGS || cdl_find_reg_locked(r, loop_key, mode) >= 0) {
        cdl_reg_unlock();
        cdl_cf_unlock((uint32_t)idx);
        return;
    }
    if (r->cf_src != NULL && r->cf_rl != cf_rl) {
        /* Single background CFRunLoop per link: keep extra distinct loop on main queue. */
        cdl_add_reg_locked(r, (uint32_t)idx, self, loop_key, mode, 0);
        cdl_reg_unlock();
        cdl_cf_unlock((uint32_t)idx);
        return;
    }
    if (r->cf_src == NULL) {
        cdl_reg_unlock();
        cdl_cf_source_ctx_t ctx;
        memset(&ctx, 0, sizeof(ctx));
        ctx.info = cdl_fire_context_raw(gen, (uint32_t)idx);
        ctx.perform = cdl_fire_cf;
        void *src = cdl_p_cf_source_create(NULL, 0, &ctx);
        if (!src) {
            cdl_reg_lock();
            if (r->valid && !r->invalidated && r->link == self && r->generation == gen)
                cdl_add_reg_locked(r, (uint32_t)idx, self, loop_key, mode, 0);
            cdl_reg_unlock();
            cdl_cf_unlock((uint32_t)idx);
            return;
        }
        void *retained_rl = cdl_p_cf_retain(cf_rl);
        /* Add source to the requested mode BEFORE publishing r->cf_src. */
        cdl_p_cf_add_source(retained_rl, src, cf_mode);
        cdl_reg_lock();
        if (!r->valid || r->invalidated || r->link != self || r->generation != gen ||
            r->reg_count >= CDL_MAX_REGS || cdl_find_reg_locked(r, loop_key, mode) >= 0) {
            cdl_reg_unlock();
            cdl_p_cf_remove_source(retained_rl, src, cf_mode);
            cdl_p_cf_source_invalidate(src);
            cdl_cf_unlock((uint32_t)idx);
            cdl_p_cf_release(src);
            cdl_p_cf_release(retained_rl);
            return;
        }
        r->cf_rl = retained_rl;
        r->cf_gen = gen;
        __atomic_store_n(&r->cf_src, src, __ATOMIC_RELEASE);
        cdl_add_reg_locked(r, (uint32_t)idx, self, loop_key, mode, 1);
        cdl_reg_unlock();
        cdl_cf_unlock((uint32_t)idx);
        logged_new = 1;
    } else {
        /* Same background CFRunLoop, additional mode: cf_lock keeps src/rl alive. */
        void *src = r->cf_src;
        void *rl = r->cf_rl;
        int mode_already_added = 0;
        for (uint32_t k = 0; k < r->reg_count; k++) {
            if (!r->regs[k].is_cf) continue;
            void *existing_cf_mode = r->regs[k].mode ? r->regs[k].mode : g_cdl_cf_common_modes;
            if (cdl_mode_equal(existing_cf_mode, cf_mode)) {
                mode_already_added = 1;
                break;
            }
        }
        cdl_reg_unlock();
        if (!mode_already_added) cdl_p_cf_add_source(rl, src, cf_mode);
        cdl_reg_lock();
        if (!r->valid || r->invalidated || r->link != self || r->generation != gen ||
            r->cf_src != src || r->reg_count >= CDL_MAX_REGS ||
            cdl_find_reg_locked(r, loop_key, mode) >= 0) {
            cdl_reg_unlock();
            if (!mode_already_added) cdl_p_cf_remove_source(rl, src, cf_mode);
            cdl_cf_unlock((uint32_t)idx);
            return;
        }
        cdl_add_reg_locked(r, (uint32_t)idx, self, loop_key, mode, 1);
        cdl_reg_unlock();
        cdl_cf_unlock((uint32_t)idx);
    }
    if (logged_new) cdl_log_ptr("[cadisplay] link scheduled on non-main run loop=", cf_rl);
}

static void cdl_hook_remove_from_runloop(void *self, void *sel, void *runloop, void *mode) {
    void *loop_key = NULL;
    void *cf_rl_unused = NULL;
    int idx;
    uint32_t gen;

    cdl_resolve_runloop(runloop, &loop_key, &cf_rl_unused);

    cdl_reg_lock();
    idx = cdl_find_by_link_locked(self);
    gen = (idx >= 0) ? g_cdl_links[idx].generation : 0;
    cdl_reg_unlock();

    if (g_cdl_trace)
        cdl_trace_registration(self, sel, idx, runloop, mode, __builtin_return_address(0));
    if (idx < 0) return;

    void *removed_mode = NULL;
    void *cf_rl = NULL;
    void *cf_src = NULL;
    int remove_cf_mode = 0;
    int detach_cf = 0;
    int release_self = 0;

    cdl_cf_lock((uint32_t)idx);
    cdl_reg_lock();
    cdl_rec_t *r = &g_cdl_links[idx];
    if (!r->valid || r->link != self || r->generation != gen) {
        cdl_reg_unlock();
        cdl_cf_unlock((uint32_t)idx);
        return;
    }
    int pos = cdl_find_reg_locked(r, loop_key, mode);
    if (pos < 0) {
        /* Removing a (loop, mode) pair that was never added is a no-op. */
        cdl_reg_unlock();
        cdl_cf_unlock((uint32_t)idx);
        return;
    }
    removed_mode = r->regs[pos].mode;
    int was_cf = r->regs[pos].is_cf;
    for (uint32_t k = (uint32_t)pos + 1; k < r->reg_count; k++) {
        r->regs[k - 1] = r->regs[k];
    }
    r->reg_count--;

    if (r->reg_count == 0) {
        uint64_t bit = 1ULL << idx;
        if (__atomic_fetch_and(&g_cdl_added_mask, ~bit, __ATOMIC_ACQ_REL) & bit)
            release_self = 1;
    }
    if (was_cf && r->cf_src && r->cf_rl) {
        void *target_cf_mode = removed_mode ? removed_mode : g_cdl_cf_common_modes;
        int any_cf_left = 0;
        int same_cf_mode_left = 0;
        for (uint32_t k = 0; k < r->reg_count; k++) {
            if (!r->regs[k].is_cf) continue;
            any_cf_left = 1;
            void *other_cf_mode = r->regs[k].mode ? r->regs[k].mode : g_cdl_cf_common_modes;
            if (cdl_mode_equal(other_cf_mode, target_cf_mode)) same_cf_mode_left = 1;
        }
        cf_rl = r->cf_rl;
        cf_src = r->cf_src;
        remove_cf_mode = !same_cf_mode_left;
        if (!any_cf_left) {
            detach_cf = 1;
            __atomic_store_n(&r->cf_src, NULL, __ATOMIC_RELEASE);
            r->cf_rl = NULL;
            r->cf_gen = 0;
        }
    }
    cdl_reg_unlock();

    if (cf_src && cf_rl) {
        void *target_cf_mode = removed_mode ? removed_mode : g_cdl_cf_common_modes;
        if (remove_cf_mode && target_cf_mode)
            cdl_p_cf_remove_source(cf_rl, cf_src, target_cf_mode);
        if (detach_cf)
            cdl_p_cf_source_invalidate(cf_src);
    }
    cdl_cf_unlock((uint32_t)idx);

    if (detach_cf) {
        cdl_p_cf_release(cf_src);
        cdl_p_cf_release(cf_rl);
    }
    if (removed_mode) cdl_p_release(removed_mode);
    if (release_self) cdl_p_release(self);
}

/* Tear down a live link slot from invalidate or dealloc. Always releases
 * target, retained modes, CF objects and (for invalidate) the runloop self
 * retain AFTER unlocking both cf_lock and g_cdl_lock. */
static int cdl_teardown_slot(void *self, int is_dealloc) {
    int idx;
    uint32_t gen;
    cdl_reg_lock();
    idx = cdl_find_by_link_locked(self);
    gen = (idx >= 0) ? g_cdl_links[idx].generation : 0;
    cdl_reg_unlock();
    if (idx < 0) return 0;

    void *target = NULL;
    void *cf_src = NULL;
    void *cf_rl = NULL;
    void *modes[CDL_MAX_REGS];
    int is_cf[CDL_MAX_REGS];
    uint32_t nregs = 0;
    int release_self = 0;

    cdl_cf_lock((uint32_t)idx);
    cdl_reg_lock();
    cdl_rec_t *r = &g_cdl_links[idx];
    if (!r->valid || r->link != self || r->generation != gen) {
        cdl_reg_unlock();
        cdl_cf_unlock((uint32_t)idx);
        return 0;
    }
    /* Free the slot as well as marking it invalid: an invalidated
     * link must not pin its slot forever, or the 64-slot table
     * fills with dead links. A fire already posted for this slot
     * still drops safely: cdl_fire_async validates valid +
     * generation under g_cdl_lock, and reuse bumps the generation. */
    uint64_t bit = 1ULL << idx;
    uint64_t prev = __atomic_fetch_and(&g_cdl_added_mask, ~bit, __ATOMIC_ACQ_REL);
    release_self = (!is_dealloc && (prev & bit)) ? 1 : 0;
    r->invalidated = 1;
    r->valid = 0;
    r->link = NULL;
    target = r->target;
    r->target = NULL;
    cf_src = r->cf_src;
    cf_rl = r->cf_rl;
    __atomic_store_n(&r->cf_src, NULL, __ATOMIC_RELEASE);
    r->cf_rl = NULL;
    r->cf_gen = 0;
    nregs = r->reg_count;
    for (uint32_t k = 0; k < nregs && k < CDL_MAX_REGS; k++) {
        modes[k] = r->regs[k].mode;
        is_cf[k] = r->regs[k].is_cf;
    }
    r->reg_count = 0;
    cdl_reg_unlock();

    if (cf_src) {
        cdl_remove_cf_modes(cf_rl, cf_src, modes, is_cf, nregs);
        cdl_p_cf_source_invalidate(cf_src);
    }
    cdl_cf_unlock((uint32_t)idx);

    if (cf_src) cdl_p_cf_release(cf_src);
    if (cf_rl) cdl_p_cf_release(cf_rl);
    for (uint32_t k = 0; k < nregs && k < CDL_MAX_REGS; k++) {
        if (modes[k]) cdl_p_release(modes[k]);
    }
    if (target) cdl_p_release(target);
    if (!is_dealloc) cdl_log("[cadisplay] link invalidated\n");
    if (release_self) cdl_p_release(self);
    return 1;
}

static void cdl_hook_invalidate(void *self, void *sel) {
    (void)sel;
    if (g_cdl_trace)
        cdl_log_ptr("[cadisplay] invalidate link=", self);
    (void)cdl_teardown_slot(self, 0);
}

/* SwiftUI ViewGraphDisplayLink replaces links via removeFromRunLoop: +
 * release without calling invalidate. Free the registry slot on dealloc
 * so dead links never exhaust the table or leak their retained target. */
static void cdl_hook_dealloc(void *self, void *sel) {
    (void)cdl_teardown_slot(self, 1);
    if (cdl_p_orig_dealloc) cdl_p_orig_dealloc(self, sel);
}

static double cdl_hook_timestamp(void *self, void *sel) {
    int idx;
    double out = 0.0;
    (void)sel;
    cdl_reg_lock();
    idx = cdl_find_by_link_locked(self);
    if (idx >= 0) out = (double)g_cdl_links[idx].timestamp_ns * 1e-9;
    cdl_reg_unlock();
    return out;
}

static double cdl_hook_duration(void *self, void *sel) {
    int idx;
    double out = 1.0 / 60.0;
    (void)sel;
    cdl_reg_lock();
    idx = cdl_find_by_link_locked(self);
    if (idx >= 0) out = (double)g_cdl_links[idx].duration_ns * 1e-9;
    cdl_reg_unlock();
    return out;
}

static double cdl_hook_target_timestamp(void *self, void *sel) {
    int idx;
    double out = 0.0;
    (void)sel;
    cdl_reg_lock();
    idx = cdl_find_by_link_locked(self);
    if (idx >= 0) out = (double)g_cdl_links[idx].target_timestamp_ns * 1e-9;
    cdl_reg_unlock();
    return out;
}

static int cdl_hook_is_paused(void *self, void *sel) {
    int idx;
    int paused = 1;
    (void)sel;
    cdl_reg_lock();
    idx = cdl_find_by_link_locked(self);
    if (idx >= 0) paused = g_cdl_links[idx].paused ? 1 : 0;
    cdl_reg_unlock();
    if (idx < 0 && g_cdl_trace)
        cdl_log_ptr("[cadisplay] pause query on untracked link=", self);
    return paused;
}

static void cdl_hook_set_paused(void *self, void *sel, int paused) {
    int idx;
    (void)sel;
    cdl_reg_lock();
    idx = cdl_find_by_link_locked(self);
    if (idx >= 0) g_cdl_links[idx].paused = paused ? 1 : 0;
    cdl_reg_unlock();
    if (g_cdl_trace) {
        cdl_log_ptr(paused ? "[cadisplay] pause link=" : "[cadisplay] resume link=", self);
        if (idx < 0) cdl_log("[cadisplay] pause setter on untracked link\n");
    }
}

static long cdl_hook_fps(void *self, void *sel) {
    int idx;
    long fps = 0;
    (void)sel;
    cdl_reg_lock();
    idx = cdl_find_by_link_locked(self);
    if (idx >= 0) fps = (long)g_cdl_links[idx].preferred_fps;
    cdl_reg_unlock();
    return fps;
}

static void cdl_hook_set_fps(void *self, void *sel, long fps) {
    int idx;
    (void)sel;
    if (fps < 0) fps = 0;
    if (fps > 60) fps = 60;
    cdl_reg_lock();
    idx = cdl_find_by_link_locked(self);
    if (idx >= 0) {
        g_cdl_links[idx].preferred_fps = (int)fps;
        g_cdl_links[idx].divisor = cdl_divisor_for_fps(fps);
        g_cdl_links[idx].rate_pref = fps > 0 ? (float)fps : 60.0f;
    }
    cdl_reg_unlock();
}

static ca_frame_rate_range_t cdl_hook_range(void *self, void *sel) {
    ca_frame_rate_range_t r;
    int idx;
    (void)sel;
    r.minimum = 30.0f;
    r.maximum = 60.0f;
    r.preferred = 60.0f;
    cdl_reg_lock();
    idx = cdl_find_by_link_locked(self);
    if (idx >= 0) {
        r.minimum = g_cdl_links[idx].rate_min;
        r.maximum = g_cdl_links[idx].rate_max;
        r.preferred = g_cdl_links[idx].rate_pref;
    }
    cdl_reg_unlock();
    return r;
}

static void cdl_hook_set_range(void *self, void *sel, ca_frame_rate_range_t range) {
    int idx;
    (void)sel;
    cdl_reg_lock();
    idx = cdl_find_by_link_locked(self);
    if (idx < 0) {
        cdl_reg_unlock();
        return;
    }
    /* CAFrameRateRangeDefault is {0, 0, 0}: preserve the sentinel and select
     * the normal maximum-rate divisor (1, 60 Hz), never 1 Hz (divisor 60). */
    if (range.minimum == 0.0f && range.maximum == 0.0f && range.preferred == 0.0f) {
        g_cdl_links[idx].rate_min = 0.0f;
        g_cdl_links[idx].rate_max = 0.0f;
        g_cdl_links[idx].rate_pref = 0.0f;
        g_cdl_links[idx].preferred_fps = 0;
        g_cdl_links[idx].divisor = 1;
        cdl_reg_unlock();
        return;
    }
    /* Clamp both minimum and maximum cleanly to [1, 60] so high ranges like
     * {120, 120, 120} never re-expand maximum past 60 Hz after clamping. */
    float min_r = range.minimum;
    float max_r = range.maximum;
    float pref = range.preferred;
    if (!(min_r == min_r) || min_r < 1.0f) min_r = 1.0f;
    if (min_r > 60.0f) min_r = 60.0f;
    if (!(max_r == max_r) || max_r > 60.0f) max_r = 60.0f;
    if (max_r <= 0.0f && pref > 0.0f && pref == pref) {
        max_r = pref > 60.0f ? 60.0f : pref;
    }
    if (max_r < min_r) max_r = min_r;

    if (!(pref == pref) || pref <= 0.0f) {
        /* preferred == 0 means no preference within [min_r, max_r]: select a
         * supported rate in range (preferring max_r clamped to 60 Hz). */
        uint32_t d = cdl_divisor_for_range(min_r, max_r, 0.0f);
        g_cdl_links[idx].rate_min = min_r;
        g_cdl_links[idx].rate_max = max_r;
        g_cdl_links[idx].rate_pref = 0.0f;
        g_cdl_links[idx].divisor = d;
        g_cdl_links[idx].preferred_fps = (int)(60u / d);
    } else {
        if (pref < min_r) pref = min_r;
        if (pref > max_r) pref = max_r;
        long target_fps = (long)(pref + 0.5f);
        g_cdl_links[idx].rate_min = min_r;
        g_cdl_links[idx].rate_max = max_r;
        g_cdl_links[idx].rate_pref = pref;
        g_cdl_links[idx].preferred_fps = (int)target_fps;
        g_cdl_links[idx].divisor = cdl_divisor_for_range(min_r, max_r, pref);
    }
    cdl_reg_unlock();
}

/* Private accessors that read the (absent) _impl of our links.
 * -[CADisplayLink maximumRefreshRate] returns frame duration in seconds
 * (CFTimeInterval, 1/60 s), matching QuartzCore / WKDisplayLinkHandler. */
static double cdl_hook_max_refresh(void *self, void *sel) { (void)self; (void)sel; return 1.0 / 60.0; }
static void *cdl_hook_display(void *self, void *sel) { (void)self; (void)sel; return NULL; }
/* Generic stubs for the rest of the private surface (integer/bool/id/void
 * returns get 0, rates get 60 Hz, offsets 0 s). */
static long cdl_stub_zero(void *self, void *sel) { (void)self; (void)sel; return 0; }
static long cdl_stub_one(void *self, void *sel) { (void)self; (void)sel; return 1; }
static long cdl_stub_sixty(void *self, void *sel) { (void)self; (void)sel; return 60; }
static double cdl_stub_d60(void *self, void *sel) { (void)self; (void)sel; return 60.0; }
static double cdl_stub_d0(void *self, void *sel) { (void)self; (void)sel; return 0.0; }

static long cdl_hook_max_fps(void *self, void *sel) {
    (void)self;
    (void)sel;
    return 60;
}

/* ------------------------------------------------------------------ */
/* Install                                                              */
/* ------------------------------------------------------------------ */

static void *cdl_sel(const char *name) {
    if (!cdl_p_sel_registerName) return NULL;
    return cdl_p_sel_registerName(name);
}

/* A late ObjC category or swizzle can replace an IMP after the two early
 * install attempts. Observe the current method; never reinstall it here. */
static void cdl_trace_imp(const char *name, int is_class, void *expected) {
    void *sel = cdl_sel(name);
    void *method = is_class ? cdl_p_class_getClassMethod(g_cdl_link_class, sel)
                            : cdl_p_class_getInstanceMethod(g_cdl_link_class, sel);
    if (!method || cdl_sign_fn(cdl_p_method_getImplementation(method)) != cdl_sign_fn(expected))
        cdl_log_name("[cadisplay] hook no longer current: ", name);
}

static void cdl_trace_check_hooks(void) {
    if (!g_cdl_hooks_installed || !cdl_p_method_getImplementation) return;
    cdl_trace_imp("displayLinkWithDisplay:target:selector:", 1, (void *)cdl_hook_factory_display);
    cdl_trace_imp("displayLinkWithTarget:selector:", 1, (void *)cdl_hook_factory);
    cdl_trace_imp("addToRunLoop:forMode:", 0, (void *)cdl_hook_add_to_runloop);
    cdl_trace_imp("removeFromRunLoop:forMode:", 0, (void *)cdl_hook_remove_from_runloop);
    cdl_trace_imp("setPaused:", 0, (void *)cdl_hook_set_paused);
    cdl_trace_imp("invalidate", 0, (void *)cdl_hook_invalidate);
}

/* Install one method. Required methods must exist; optional ones
 * are skipped silently when absent. Returns 0 on success, -1 when
 * a required method is missing. */
static int cdl_install_one(void *cls, const char *sel_name, void *imp, int is_class, int required) {
    void *sel;
    void *m;
    if (!cdl_p_method_setImplementation) return required ? -1 : 0;
    sel = cdl_sel(sel_name);
    if (!sel) return required ? -1 : 0;
    if (is_class) {
        if (!cdl_p_class_getClassMethod) return required ? -1 : 0;
        m = cdl_p_class_getClassMethod(cls, sel);
    } else {
        if (!cdl_p_class_getInstanceMethod) return required ? -1 : 0;
        m = cdl_p_class_getInstanceMethod(cls, sel);
    }
    if (!m) {
        if (required) {
            cdl_log("[cadisplay] required CADisplayLink method missing: ");
            cdl_log(sel_name);
            cdl_log("\n");
            return -1;
        }
        return 0;
    }
    if (!is_class && cdl_p_class_addMethod && cdl_p_objc_getClass) {
        /* An inherited method (23G90 CADisplayLink has no own -init) must be
         * added to the class: method_setImplementation on the shared Method
         * would replace -[NSObject init] for every class in the process. */
        void *ns = cdl_p_objc_getClass("NSObject");
        void *m_ns = ns && ns != cls ? cdl_p_class_getInstanceMethod(ns, sel) : NULL;
        if (m == m_ns) {
            const char *(*types)(void *) = (const char *(*)(void *))cdl_sign_fn(cdl_dlsym("method_getTypeEncoding"));
            const char *t = types ? types(m) : NULL;
            return cdl_p_class_addMethod(cls, sel, imp, t ? t : "@@:") || !required ? 0 : -1;
        }
    }
    cdl_p_method_setImplementation(m, imp);
    return 0;
}

static void *cdl_xpc_double_arr2(void *(*arr_create)(void *, size_t),
                                 void (*arr_set_double)(void *, size_t, double),
                                 double a, double b) {
    void *arr = arr_create(NULL, 0);
    if (!arr) return NULL;
    arr_set_double(arr, (size_t)-1, a);
    arr_set_double(arr, (size_t)-1, b);
    return arr;
}

static void *cdl_xpc_double_arr4(void *(*arr_create)(void *, size_t),
                                 void (*arr_set_double)(void *, size_t, double),
                                 double a, double b, double c, double d) {
    void *arr = arr_create(NULL, 0);
    if (!arr) return NULL;
    arr_set_double(arr, (size_t)-1, a);
    arr_set_double(arr, (size_t)-1, b);
    arr_set_double(arr, (size_t)-1, c);
    arr_set_double(arr, (size_t)-1, d);
    return arr;
}

/* Build a default FBSDisplayConfiguration matching bks/fakeboard geometry.
 * With no CARenderServer displays, +[UIScreen initialize] creates mainScreen
 * with displayConfiguration == nil; Solarium UIKitCore asserts non-nil. */
static void *cdl_build_default_display_config(void) {
    void *(*dict_create)(const char *const *, const void **, size_t) =
        (void *(*)(const char *const *, const void **, size_t))cdl_sign_fn(cdl_dlsym("xpc_dictionary_create"));
    void (*dict_set_val)(void *, const char *, void *) =
        (void (*)(void *, const char *, void *))cdl_sign_fn(cdl_dlsym("xpc_dictionary_set_value"));
    void (*dict_set_i64)(void *, const char *, int64_t) =
        (void (*)(void *, const char *, int64_t))cdl_sign_fn(cdl_dlsym("xpc_dictionary_set_int64"));
    void (*dict_set_u64)(void *, const char *, uint64_t) =
        (void (*)(void *, const char *, uint64_t))cdl_sign_fn(cdl_dlsym("xpc_dictionary_set_uint64"));
    void (*dict_set_bool)(void *, const char *, int) =
        (void (*)(void *, const char *, int))cdl_sign_fn(cdl_dlsym("xpc_dictionary_set_bool"));
    void (*dict_set_dbl)(void *, const char *, double) =
        (void (*)(void *, const char *, double))cdl_sign_fn(cdl_dlsym("xpc_dictionary_set_double"));
    void (*dict_set_str)(void *, const char *, const char *) =
        (void (*)(void *, const char *, const char *))cdl_sign_fn(cdl_dlsym("xpc_dictionary_set_string"));
    void *(*arr_create)(void *, size_t) =
        (void *(*)(void *, size_t))cdl_sign_fn(cdl_dlsym("xpc_array_create"));
    void (*arr_set_dbl)(void *, size_t, double) =
        (void (*)(void *, size_t, double))cdl_sign_fn(cdl_dlsym("xpc_array_set_double"));
    void (*xpc_rel)(void *) =
        (void (*)(void *))cdl_sign_fn(cdl_dlsym("xpc_release"));
    void *(*msg_id0)(void *, void *) = (void *(*)(void *, void *))cdl_sign_fn(cdl_dlsym("objc_msgSend"));
    void *(*msg_id1)(void *, void *, void *) = (void *(*)(void *, void *, void *))msg_id0;
    void *fbs_cls = cdl_p_objc_getClass ? cdl_p_objc_getClass("FBSDisplayConfiguration") : NULL;
    void *root, *ident, *mode, *bounds, *nbounds, *pxsz, *overscan, *obj, *cfg = NULL;

    if (!dict_create || !dict_set_val || !dict_set_i64 || !dict_set_u64 ||
        !dict_set_bool || !dict_set_dbl || !dict_set_str || !arr_create ||
        !arr_set_dbl || !msg_id0 || !fbs_cls || !xpc_rel) {
        cdl_log_ptr("[cadisplay] displayConfig missing sym fbs_cls=", fbs_cls);
        cdl_log_ptr("[cadisplay] displayConfig dict_create=", (void *)dict_create);
        return NULL;
    }

    screen_geometry_t g = screen_geometry(cdl_getenv("IOSWINE_SCREEN"));

    ident = dict_create(NULL, NULL, 0);
    mode = dict_create(NULL, NULL, 0);
    root = dict_create(NULL, NULL, 0);
    if (!ident || !mode || !root) {
        if (ident) xpc_rel(ident);
        if (mode) xpc_rel(mode);
        if (root) xpc_rel(root);
        return NULL;
    }

    dict_set_str(ident, "bsx_class", "FBSDisplayIdentity");
    dict_set_i64(ident, "type", 0);
    dict_set_i64(ident, "connectionType", 0);
    dict_set_bool(ident, "mainLike", 1);
    dict_set_u64(ident, "displayID", 1);
    dict_set_u64(ident, "connectionSeed", 1);
    dict_set_i64(ident, "pid", 0);
    dict_set_bool(ident, "external", 0);
    dict_set_str(ident, "uniqueID", FB_DISPLAY_HW_ID);
    dict_set_bool(ident, "secure", 1);

    dict_set_str(mode, "bsx_class", "FBSDisplayMode");
    dict_set_u64(mode, "width", (uint64_t)g.width_px);
    dict_set_u64(mode, "height", (uint64_t)g.height_px);
    dict_set_u64(mode, "preferredScale", screen_preferred_scale(g));
    dict_set_dbl(mode, "scaleOverride", screen_scale_override(g));
    dict_set_dbl(mode, "refreshRate", 60.0);
    dict_set_i64(mode, "gamut", 0);
    dict_set_i64(mode, "hdr", 0);
    dict_set_i64(mode, "rotation", 0);
    dict_set_bool(mode, "virtual", 0);

    dict_set_str(root, "bsx_class", "FBSDisplayConfiguration");
    dict_set_val(root, "identity", ident);
    dict_set_val(root, "currentMode", mode);
    dict_set_val(root, "preferredMode", mode);

    bounds = cdl_xpc_double_arr4(arr_create, arr_set_dbl, 0.0, 0.0, g.width_px / g.scale, g.height_px / g.scale);
    nbounds = cdl_xpc_double_arr4(arr_create, arr_set_dbl, 0.0, 0.0, g.width_px, g.height_px);
    pxsz = cdl_xpc_double_arr2(arr_create, arr_set_dbl, g.width_px, g.height_px);
    overscan = cdl_xpc_double_arr2(arr_create, arr_set_dbl, 1.0, 1.0);
    if (bounds) dict_set_val(root, "bounds", bounds);
    if (nbounds) dict_set_val(root, "nativeBounds", nbounds);
    if (pxsz) dict_set_val(root, "pixelSize", pxsz);
    if (overscan) dict_set_val(root, "safeOverscanRatio", overscan);

    dict_set_dbl(root, "latency", 0.0);
    dict_set_str(root, "hardwareIdentifier", FB_DISPLAY_HW_ID);
    dict_set_str(root, "name", FB_DISPLAY_NAME);
    dict_set_str(root, "deviceName", FB_DISPLAY_NAME);
    dict_set_u64(root, "seed", 1);
    dict_set_bool(root, "notComparable", 0);
    dict_set_i64(root, "tags", 0);
    dict_set_bool(root, "cloningSupported", 0);
    dict_set_bool(root, "overscanned", 0);
    dict_set_i64(root, "overscanCompensation", 0);

    if (bounds && nbounds && pxsz && overscan) {
        obj = msg_id0(fbs_cls, cdl_p_sel_registerName("alloc"));
        cfg = obj ? msg_id1(obj, cdl_p_sel_registerName("initWithXPCDictionary:"), root) : NULL;
    }

    if (bounds) xpc_rel(bounds);
    if (nbounds) xpc_rel(nbounds);
    if (pxsz) xpc_rel(pxsz);
    if (overscan) xpc_rel(overscan);
    xpc_rel(ident);
    xpc_rel(mode);
    xpc_rel(root);
    return cfg;
}

static void *cdl_primary_configuration(void) {
    void *existing = __atomic_load_n(&g_cdl_uiscreen_fallback_cfg, __ATOMIC_ACQUIRE);
    if (existing) return existing;
    /* FBS decodes from XPC without consulting UIScreen. Publish the complete
     * owned object before entering UIKit; never hold a lock across ObjC. */
    void *cfg = cdl_build_default_display_config();
    if (!cfg) {
        cdl_log("[cadisplay] UIScreen displayConfiguration fallback failed\n");
        return NULL;
    }
    if (!__atomic_compare_exchange_n(&g_cdl_uiscreen_fallback_cfg, &existing, cfg, 0,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        cdl_p_release(cfg);
        return existing;
    }
    cdl_log("[cadisplay] UIScreen displayConfiguration fallback built\n");
    return cfg;
}

/* A screen UIKit built before these hooks were installed (an app or SDK
 * reading +[UIScreen mainScreen] from +load or a static initializer, before
 * the first install attempt: Spotify's frameworks) went through the original
 * -initWithDisplayConfiguration:nil forceMainScreen:YES. -[UIScreen
 * _computeMetrics:] then uses scale 1.0 for a nil configuration, so every
 * layer rasterized at 1x and the app looked like a low-resolution upscale.
 * Answering the getter is not enough: the metrics are cached. Re-run them
 * once with the primary configuration on the main queue, outside the getter
 * and any UIKit call that is in progress. */
static void *g_cdl_uiscreen_repaired;

static void cdl_repair_screen(void *screen) {
    void *cfg = cdl_primary_configuration();
    void *sel = cdl_sel("displayConfiguration");
    if (!screen || !cfg || !sel || !cdl_p_uiscreen_orig_disp_cfg || !cdl_p_msgsend3) return;
    if (cdl_p_uiscreen_orig_disp_cfg(screen, sel)) return; /* UIKit attached one meanwhile */
    cdl_p_msgsend3(screen, cdl_sel("_updateDisplayConfiguration:"), cfg);
    cdl_log("[cadisplay] UIScreen without a display configuration updated (scale was 1)\n");
}

static void *cdl_hook_uiscreen_display_cfg(void *self, void *sel) {
    void *cfg = cdl_p_uiscreen_orig_disp_cfg(self, sel);
    if (cfg) return cfg;
    void *none = NULL;
    if (self && cdl_p_dispatch_async_f && g_cdl_main_queue &&
        __atomic_compare_exchange_n(&g_cdl_uiscreen_repaired, &none, self, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        cdl_p_dispatch_async_f(g_cdl_main_queue, self, cdl_repair_screen);
    return cdl_primary_configuration();
}

static void *cdl_hook_uiscreen_init(void *self, void *sel, void *cfg, _Bool force_main) {
    /* 23G90 +initialize sends (nil, YES) when it has no initial CA display.
     * Its initializer writes the identity and computes metrics directly from
     * this argument. The later scene connection then finds the same screen. */
    if (!cfg && force_main) cfg = cdl_primary_configuration();
    return cdl_p_uiscreen_orig_init(self, sel, cfg, force_main);
}

static void cdl_install_uiscreen_hook(void) {
    void *scr_cls = cdl_p_objc_getClass ? cdl_p_objc_getClass("UIScreen") : NULL;
    void *sel = cdl_p_sel_registerName ? cdl_p_sel_registerName("displayConfiguration") : NULL;
    void *m = (scr_cls && sel && cdl_p_class_getInstanceMethod)
        ? cdl_p_class_getInstanceMethod(scr_cls, sel) : NULL;
    if (!m || !cdl_p_method_getImplementation) return;
    cdl_p_uiscreen_orig_disp_cfg = cdl_sign_fn(cdl_p_method_getImplementation(m));
    if (!cdl_p_uiscreen_orig_disp_cfg) return;
    cdl_p_method_setImplementation(m, (void *)cdl_hook_uiscreen_display_cfg);
    cdl_log("[cadisplay] UIScreen displayConfiguration hook installed\n");
    /* Without a CARenderServer display UIKit reports 0 fps; Telegram builds
     * CAFrameRateRange(30, maximumFramesPerSecond, ...) and traps on max 0. */
    cdl_install_one(scr_cls, "maximumFramesPerSecond", (void *)cdl_hook_max_fps, 0, 0);

    const char *fb = cdl_getenv("IOSWINE_FAKEBOARD");
    if (!fb || fb[0] != '1' || fb[1]) return;
    sel = cdl_p_sel_registerName("initWithDisplayConfiguration:forceMainScreen:");
    m = cdl_p_class_getInstanceMethod(scr_cls, sel);
    if (!m) return;
    cdl_p_uiscreen_orig_init = cdl_sign_fn(cdl_p_method_getImplementation(m));
    if (cdl_p_uiscreen_orig_init) cdl_p_method_setImplementation(m, (void *)cdl_hook_uiscreen_init);
}

/* ------------------------------------------------------------------ */
/* FBSDisplayMonitor (23G90 FrontBoardServices)                         */
/*                                                                      */
/* -[FBSDisplayMonitor _initWithBookendObserver:transformer:] takes     */
/* [[CADisplay displays] firstObject] and traps ("failed to find the    */
/* main CADisplay") when CARenderServer reports no displays, which is   */
/* always the case here. UIActivityViewController reaches it through    */
/* +[FBDisplayManager sharedInstance] from -[SHSheetScene               */
/* initWithSession:]. With no CADisplay, skip the original (and its     */
/* FBSDisplaySource) and answer the accessors from the primary          */
/* configuration instead.                                               */
/* ------------------------------------------------------------------ */

static unsigned long cdl_cadisplay_count(void) {
    void *(*send)(void *, void *) = (void *(*)(void *, void *))cdl_p_msgsend3;
    void *cls = cdl_p_objc_getClass("CADisplay");
    void *displays = cls ? send(cls, cdl_sel("displays")) : NULL;
    if (!displays) return 0;
    return ((unsigned long (*)(void *, void *))cdl_p_msgsend3)(displays, cdl_sel("count"));
}

static void *cdl_hook_fbs_init(void *self, void *sel, void *observer, void *transformer) {
    if (cdl_cadisplay_count() > 0) return cdl_p_fbs_orig_init(self, sel, observer, transformer);
    if (!__atomic_exchange_n(&g_cdl_fbs_fallback_logged, 1, __ATOMIC_ACQ_REL))
        cdl_log("[cadisplay] FBSDisplayMonitor fallback init (no CADisplay)\n");
    if (!cdl_p_nsobject_init) return self;
    return cdl_p_nsobject_init(self, cdl_sel("init"));
}

static void *cdl_fbs_primary_identity(void) {
    void *cfg = cdl_primary_configuration();
    return cfg ? ((void *(*)(void *, void *))cdl_p_msgsend3)(cfg, cdl_sel("identity")) : NULL;
}

static void *cdl_hook_fbs_main_cfg(void *self, void *sel) {
    void *cfg = cdl_p_fbs_orig_main_cfg(self, sel);
    return cfg ? cfg : cdl_primary_configuration();
}

static void *cdl_hook_fbs_main_ident(void *self, void *sel) {
    void *ident = cdl_p_fbs_orig_main_ident(self, sel);
    return ident ? ident : cdl_fbs_primary_identity();
}

static void *cdl_hook_fbs_connected(void *self, void *sel) {
    void *set = cdl_p_fbs_orig_connected(self, sel);
    if (set && ((unsigned long (*)(void *, void *))cdl_p_msgsend3)(set, cdl_sel("count")) > 0)
        return set;
    void *ident = ((void *(*)(void *, void *))cdl_p_msgsend3)(self, cdl_sel("mainIdentity"));
    void *set_cls = cdl_p_objc_getClass("NSSet");
    if (!ident || !set_cls) return set;
    return ((void *(*)(void *, void *, void *))cdl_p_msgsend3)(set_cls, cdl_sel("setWithObject:"), ident);
}

static void *cdl_hook_fbs_cfg_for_ident(void *self, void *sel, void *identity) {
    void *cfg = cdl_p_fbs_orig_cfg_for_ident(self, sel, identity);
    if (cfg || !identity) return cfg;
    void *main_ident = ((void *(*)(void *, void *))cdl_p_msgsend3)(self, cdl_sel("mainIdentity"));
    if (!main_ident) return NULL;
    if (identity != main_ident &&
        !((signed char (*)(void *, void *, void *))cdl_p_msgsend3)(identity, cdl_sel("isEqual:"), main_ident))
        return NULL;
    return cdl_primary_configuration();
}

/* The signed current IMP of one FBSDisplayMonitor method, or NULL. */
static void *cdl_fbs_orig(void *cls, const char *name) {
    void *m = cdl_p_class_getInstanceMethod(cls, cdl_sel(name));
    return m ? cdl_sign_fn(cdl_p_method_getImplementation(m)) : NULL;
}

static void cdl_fbs_apply(void *cls, const char *name, void *imp) {
    void *m = cdl_p_class_getInstanceMethod(cls, cdl_sel(name));
    if (m) cdl_p_method_setImplementation(m, imp);
}

/* Idempotent. Returns 1 once installed. */
static int cdl_install_fbs_display_monitor_hooks(void) {
    if (__atomic_load_n(&g_cdl_fbs_installed, __ATOMIC_ACQUIRE)) return 1;
    if (!cdl_p_objc_getClass || !cdl_p_class_getInstanceMethod || !cdl_p_method_getImplementation ||
        !cdl_p_method_setImplementation || !cdl_p_msgsend3 || !cdl_p_sel_registerName)
        return 0;
    void *cls = cdl_p_objc_getClass("FBSDisplayMonitor");
    if (!cls) return 0;
    void *ns = cdl_p_objc_getClass("NSObject");
    void *ns_init = ns ? cdl_p_class_getInstanceMethod(ns, cdl_sel("init")) : NULL;
    void *o_init = cdl_fbs_orig(cls, "_initWithBookendObserver:transformer:");
    void *o_cfg = cdl_fbs_orig(cls, "mainConfiguration");
    void *o_ident = cdl_fbs_orig(cls, "mainIdentity");
    void *o_conn = cdl_fbs_orig(cls, "connectedIdentities");
    void *o_for = cdl_fbs_orig(cls, "configurationForIdentity:");
    if (__atomic_exchange_n(&g_cdl_fbs_installed, 1, __ATOMIC_ACQ_REL)) return 1;
    if (ns_init) cdl_p_nsobject_init = (void *(*)(void *, void *))cdl_sign_fn(cdl_p_method_getImplementation(ns_init));
    /* Publish originals before the hooks can run. */
    if (o_cfg) {
        cdl_p_fbs_orig_main_cfg = (void *(*)(void *, void *))o_cfg;
        cdl_fbs_apply(cls, "mainConfiguration", (void *)cdl_hook_fbs_main_cfg);
    }
    if (o_ident) {
        cdl_p_fbs_orig_main_ident = (void *(*)(void *, void *))o_ident;
        cdl_fbs_apply(cls, "mainIdentity", (void *)cdl_hook_fbs_main_ident);
    }
    if (o_conn) {
        cdl_p_fbs_orig_connected = (void *(*)(void *, void *))o_conn;
        cdl_fbs_apply(cls, "connectedIdentities", (void *)cdl_hook_fbs_connected);
    }
    if (o_for) {
        cdl_p_fbs_orig_cfg_for_ident = (void *(*)(void *, void *, void *))o_for;
        cdl_fbs_apply(cls, "configurationForIdentity:", (void *)cdl_hook_fbs_cfg_for_ident);
    }
    if (o_init && cdl_p_nsobject_init) {
        cdl_p_fbs_orig_init = (void *(*)(void *, void *, void *, void *))o_init;
        cdl_fbs_apply(cls, "_initWithBookendObserver:transformer:", (void *)cdl_hook_fbs_init);
    }
    cdl_log("[cadisplay] FBSDisplayMonitor hooks installed\n");
    return 1;
}

/* Runs on the main queue; never inside the image-load callback, which
 * holds the ObjC runtime lock. */
static void cdl_fbs_retry(void *ctx) {
    (void)ctx;
    cdl_install_fbs_display_monitor_hooks();
    __atomic_store_n(&g_cdl_fbs_retry_pending, 0, __ATOMIC_RELEASE);
}

static void cdl_fbs_image_loaded(const void *mh) {
    (void)mh;
    if (__atomic_load_n(&g_cdl_fbs_installed, __ATOMIC_ACQUIRE)) return;
    if (!cdl_p_dispatch_async_f || !g_cdl_main_queue) return;
    if (__atomic_exchange_n(&g_cdl_fbs_retry_pending, 1, __ATOMIC_ACQ_REL)) return;
    cdl_p_dispatch_async_f(g_cdl_main_queue, NULL, cdl_fbs_retry);
}

static void cdl_install_fbs_watcher(void) {
    if (cdl_install_fbs_display_monitor_hooks()) return;
    if (__atomic_exchange_n(&g_cdl_fbs_watcher_added, 1, __ATOMIC_ACQ_REL)) return;
    void (*add)(void (*)(const void *)) =
        (void (*)(void (*)(const void *)))cdl_sign_fn(cdl_dlsym("objc_addLoadImageFunc"));
    if (add) add(cdl_fbs_image_loaded);
}

static void cdl_resolve_cf(void) {
    cdl_p_cf_source_create = (void *(*)(void *, long, cdl_cf_source_ctx_t *))cdl_sign_fn(cdl_dlsym("CFRunLoopSourceCreate"));
    cdl_p_cf_add_source = (void (*)(void *, void *, void *))cdl_sign_fn(cdl_dlsym("CFRunLoopAddSource"));
    cdl_p_cf_remove_source = (void (*)(void *, void *, void *))cdl_sign_fn(cdl_dlsym("CFRunLoopRemoveSource"));
    cdl_p_cf_source_signal = (void (*)(void *))cdl_sign_fn(cdl_dlsym("CFRunLoopSourceSignal"));
    cdl_p_cf_source_invalidate = (void (*)(void *))cdl_sign_fn(cdl_dlsym("CFRunLoopSourceInvalidate"));
    cdl_p_cf_wakeup = (void (*)(void *))cdl_sign_fn(cdl_dlsym("CFRunLoopWakeUp"));
    cdl_p_cf_retain = (void *(*)(void *))cdl_sign_fn(cdl_dlsym("CFRetain"));
    cdl_p_cf_release = (void (*)(void *))cdl_sign_fn(cdl_dlsym("CFRelease"));
    cdl_p_cf_equal = (unsigned char (*)(const void *, const void *))cdl_sign_fn(cdl_dlsym("CFEqual"));
    void **modes = (void **)cdl_dlsym("kCFRunLoopCommonModes");
    g_cdl_cf_common_modes = modes ? *modes : NULL;
    g_cdl_cf_ready = cdl_p_cf_source_create && cdl_p_cf_add_source && cdl_p_cf_remove_source &&
        cdl_p_cf_source_signal && cdl_p_cf_source_invalidate && cdl_p_cf_wakeup &&
        cdl_p_cf_retain && cdl_p_cf_release && g_cdl_cf_common_modes;
    if (!g_cdl_cf_ready) cdl_log("[cadisplay] CFRunLoop source symbols missing, non-main links fire on main\n");
    /* Main-queue delivery honours the run-loop mode a main link was added in.
     * IOSWINE_CADISPLAYLINK_ANY_MODE=1 restores firing in every mode. */
    cdl_p_cf_get_main = (void *(*)(void))cdl_sign_fn(cdl_dlsym("CFRunLoopGetMain"));
    cdl_p_cf_copy_current_mode = (void *(*)(void *))cdl_sign_fn(cdl_dlsym("CFRunLoopCopyCurrentMode"));
    const char *any = cdl_getenv("IOSWINE_CADISPLAYLINK_ANY_MODE");
    g_cdl_mode_gate = cdl_p_cf_get_main && cdl_p_cf_copy_current_mode && cdl_p_cf_release &&
        cdl_p_cf_equal && g_cdl_cf_common_modes && !(any && any[0] == '1' && any[1] == '\0');
}

static int cdl_install_hooks(void) {
    const char *off;
    void *cls;
    cdl_log("[cadisplay] install hooks\n");
    if (g_cdl_hooks_installed) return 0;
    off = cdl_getenv("IOSWINE_NO_CADISPLAYLINK");
    if (off && off[0] == '1' && off[1] == '\0') {
        cdl_log("[cadisplay] display-link hooks disabled by IOSWINE_NO_CADISPLAYLINK=1\n");
        return -1;
    }
    /* Resolve everything first: the install is all-or-nothing. */
    cdl_p_objc_getClass = (void *(*)(const char *))cdl_sign_fn(cdl_dlsym("objc_getClass"));
    cdl_p_sel_registerName = (void *(*)(const char *))cdl_sign_fn(cdl_dlsym("sel_registerName"));
    cdl_p_sel_getName = (const char *(*)(void *))cdl_sign_fn(cdl_dlsym("sel_getName"));
    cdl_p_class_getClassMethod = (void *(*)(void *, void *))cdl_sign_fn(cdl_dlsym("class_getClassMethod"));
    cdl_p_class_getInstanceMethod = (void *(*)(void *, void *))cdl_sign_fn(cdl_dlsym("class_getInstanceMethod"));
    cdl_p_method_setImplementation = (void *(*)(void *, void *))cdl_sign_fn(cdl_dlsym("method_setImplementation"));
    cdl_p_method_getImplementation = (void *(*)(void *))cdl_sign_fn(cdl_dlsym("method_getImplementation"));
    cdl_p_class_addMethod = (int (*)(void *, void *, void *, const char *))cdl_sign_fn(cdl_dlsym("class_addMethod"));
    cdl_p_class_createInstance = (void *(*)(void *, size_t))cdl_sign_fn(cdl_dlsym("class_createInstance"));
    cdl_p_retain = (void *(*)(void *))cdl_sign_fn(cdl_dlsym("objc_retain"));
    cdl_p_release = (void (*)(void *))cdl_sign_fn(cdl_dlsym("objc_release"));
    cdl_p_autorelease = (void *(*)(void *))cdl_sign_fn(cdl_dlsym("objc_autorelease"));
    cdl_p_dispatch_get_main_queue = (void *(*)(void))cdl_sign_fn(cdl_dlsym("dispatch_get_main_queue"));
    cdl_p_dispatch_async_f = (void (*)(void *, void *, void (*)(void *)))cdl_sign_fn(cdl_dlsym("dispatch_async_f"));
    cdl_p_msgsend3 = (void (*)(void *, void *, void *))cdl_sign_fn(cdl_dlsym("objc_msgSend"));
    /* dispatch_get_main_queue() is a header macro on Darwin, not an export:
     * fall back to the main queue object itself. */
    void *main_q_obj = cdl_p_dispatch_get_main_queue ? NULL : cdl_dlsym("_dispatch_main_q");
    if (!cdl_p_dispatch_get_main_queue && !main_q_obj) cdl_log("[cadisplay] no main queue symbol\n");
    if (!cdl_p_objc_getClass || !cdl_p_sel_registerName || !cdl_p_sel_getName ||
        !cdl_p_class_getClassMethod || !cdl_p_class_getInstanceMethod ||
        !cdl_p_method_setImplementation || !cdl_p_class_createInstance || !cdl_p_retain || !cdl_p_release ||
        (!cdl_p_dispatch_get_main_queue && !main_q_obj) || !cdl_p_dispatch_async_f || !cdl_p_msgsend3) {
        cdl_log("[cadisplay] display-link hooks unavailable (missing runtime symbols)\n");
        return -1;
    }
    cls = cdl_p_objc_getClass("CADisplayLink");
    if (!cls) {
        cdl_log("[cadisplay] CADisplayLink class not found, hooks off\n");
        return -1;
    }
    g_cdl_link_class = cls;
    g_cdl_main_queue = cdl_p_dispatch_get_main_queue ? cdl_p_dispatch_get_main_queue() : main_q_obj;
    if (!g_cdl_main_queue) {
        cdl_log("[cadisplay] main queue unavailable, hooks off\n");
        return -1;
    }
    const char *trace = cdl_getenv("IOSWINE_CADISPLAYLINK_TRACE");
    if (trace && trace[0] == '1' && trace[1] == '\0') {
        cdl_p_object_getClassName = (const char *(*)(void *))cdl_sign_fn(cdl_dlsym("object_getClassName"));
        if (!cdl_p_method_getImplementation) cdl_log("[cadisplay] IMP probe unavailable\n");
        cdl_log("[cadisplay] link trace enabled\n");
        g_cdl_trace = 1;
    }
    /* Factory methods (required): the crash lives here. */
    if (cdl_install_one(cls, "displayLinkWithDisplay:target:selector:",
                        (void *)cdl_hook_factory_display, 1, 1) != 0) return -1;
    if (cdl_install_one(cls, "displayLinkWithTarget:selector:",
                        (void *)cdl_hook_factory, 1, 1) != 0) return -1;
    /* Instance methods (required). */
    if (cdl_install_one(cls, "init", (void *)cdl_hook_init, 0, 1) != 0) return -1;
    if (cdl_install_one(cls, "addToRunLoop:forMode:", (void *)cdl_hook_add_to_runloop, 0, 1) != 0) return -1;
    if (cdl_install_one(cls, "removeFromRunLoop:forMode:", (void *)cdl_hook_remove_from_runloop, 0, 1) != 0) return -1;
    if (cdl_install_one(cls, "invalidate", (void *)cdl_hook_invalidate, 0, 1) != 0) return -1;
    {
        void *ns_cls = cdl_p_objc_getClass("NSObject");
        void *dealloc_sel = cdl_sel("dealloc");
        if (ns_cls && dealloc_sel) {
            void *m_ns = cdl_p_class_getInstanceMethod(ns_cls, dealloc_sel);
            void *m_cls = cdl_p_class_getInstanceMethod(cls, dealloc_sel);
            if (m_cls && m_cls != m_ns) {
                cdl_p_orig_dealloc = (void (*)(void *, void *))cdl_sign_fn(
                    cdl_p_method_setImplementation(m_cls, (void *)cdl_hook_dealloc));
            } else if (m_ns && cdl_p_method_getImplementation && cdl_p_class_addMethod) {
                cdl_p_orig_dealloc = (void (*)(void *, void *))cdl_sign_fn(
                    cdl_p_method_getImplementation(m_ns));
                cdl_p_class_addMethod(cls, dealloc_sel, (void *)cdl_hook_dealloc, "v@:");
            }
        }
    }
    if (cdl_install_one(cls, "timestamp", (void *)cdl_hook_timestamp, 0, 1) != 0) return -1;
    if (cdl_install_one(cls, "duration", (void *)cdl_hook_duration, 0, 1) != 0) return -1;
    if (cdl_install_one(cls, "targetTimestamp", (void *)cdl_hook_target_timestamp, 0, 1) != 0) return -1;
    if (cdl_install_one(cls, "isPaused", (void *)cdl_hook_is_paused, 0, 1) != 0) return -1;
    if (cdl_install_one(cls, "setPaused:", (void *)cdl_hook_set_paused, 0, 1) != 0) return -1;
    if (cdl_install_one(cls, "preferredFramesPerSecond", (void *)cdl_hook_fps, 0, 1) != 0) return -1;
    if (cdl_install_one(cls, "setPreferredFramesPerSecond:", (void *)cdl_hook_set_fps, 0, 1) != 0) return -1;
    cdl_install_one(cls, "maximumFramesPerSecond", (void *)cdl_hook_max_fps, 0, 0); /* absent on iOS 26 */
    cdl_install_one(cls, "maximumRefreshRate", (void *)cdl_hook_max_refresh, 0, 0);
    cdl_install_one(cls, "display", (void *)cdl_hook_display, 0, 0);
    {
        static const char *const zero[] = { "setUserInfo:", "userInfo", "setFrameInterval:",
            "highFrameRateReason", "setHighFrameRateReason:", "setHighFrameRateReasons:count:",
            "setPriority:", "priority", "setLocalEarlyWakeupOffset:", 0 };
        for (int i = 0; zero[i]; i++) cdl_install_one(cls, zero[i], (void *)cdl_stub_zero, 0, 0);
        cdl_install_one(cls, "active", (void *)cdl_stub_one, 0, 0);
        cdl_install_one(cls, "frameInterval", (void *)cdl_stub_one, 0, 0);
        cdl_install_one(cls, "minimumFrameDuration", (void *)cdl_stub_one, 0, 0);
        cdl_install_one(cls, "actualFramesPerSecond", (void *)cdl_stub_sixty, 0, 0);
        cdl_install_one(cls, "heartbeatRate", (void *)cdl_stub_d60, 0, 0);
        cdl_install_one(cls, "localEarlyWakeupOffset", (void *)cdl_stub_d0, 0, 0);
    }
    /* Optional: present on iOS 15+, absent on older runtimes. */
    cdl_install_one(cls, "preferredFrameRateRange", (void *)cdl_hook_range, 0, 0);
    cdl_install_one(cls, "setPreferredFrameRateRange:", (void *)cdl_hook_set_range, 0, 0);
    /* Defensive: if the runtime also exposes a plain `paused`
     * getter (the property declares getter=isPaused, so this is
     * normally absent), hook it the same way. */
    cdl_install_one(cls, "paused", (void *)cdl_hook_is_paused, 0, 0);
    cdl_install_uiscreen_hook();
    cdl_resolve_cf();
    cdl_install_fbs_watcher();
    g_cdl_hooks_installed = 1;
    cdl_log_ptr("[cadisplay] display-link hooks installed, class=", cls);
    return 0;
}

int cadisplay_link_install_hooks(void) {
    static int installing;
    if (g_cdl_hooks_installed) return 0;
    /* Symbol resolution and class realization may themselves send IPC. Never
     * wait for ourselves or capture an already-replaced IMP on a retry. */
    if (__atomic_exchange_n(&installing, 1, __ATOMIC_ACQ_REL)) return -1;
    int rc = cdl_install_hooks();
    __atomic_store_n(&installing, 0, __ATOMIC_RELEASE);
    return rc;
}

#ifdef CADISPLAYLINK_HOST_TEST
void cadisplay_link_test_configure(const cdl_ops_t *ops) {
    g_cdl_ops = ops;
    cdl_reset_all();
    g_cdl_ticks = 0;
    g_cdl_fired = 0;
    g_cdl_dropped = 0;
    g_cdl_created = 0;
    g_cdl_faults_avoided = 0;
    g_cdl_generation = 0;
    g_cdl_hooks_installed = 0;
    g_cdl_trace = 0;
    g_cdl_trace_pulses = 0;
    g_cdl_trace_drained = 0;
    g_cdl_snapshot_pending = 0;
    g_cdl_pulse_ts = 0;
    g_cdl_pulse_interval = 0;
    g_cdl_mode_skipped = 0;
    g_cdl_mode_gate = 0;
    g_cdl_clock_offset_ns = 0;
    g_cdl_clock_offset_valid = 0;
    g_cdl_summary_at = 0;
    g_cdl_link_class = NULL;
    g_cdl_main_queue = NULL;
    cdl_p_objc_getClass = NULL;
    cdl_p_sel_registerName = NULL;
    cdl_p_sel_getName = NULL;
    cdl_p_class_getClassMethod = NULL;
    cdl_p_class_getInstanceMethod = NULL;
    cdl_p_method_setImplementation = NULL;
    cdl_p_method_getImplementation = NULL;
    cdl_p_class_addMethod = NULL;
    cdl_p_orig_dealloc = NULL;
    cdl_p_class_createInstance = NULL;
    cdl_p_retain = NULL;
    cdl_p_release = NULL;
    cdl_p_autorelease = NULL;
    cdl_p_dispatch_get_main_queue = NULL;
    cdl_p_dispatch_async_f = NULL;
    cdl_p_msgsend3 = NULL;
    cdl_p_uiscreen_orig_disp_cfg = NULL;
    cdl_p_uiscreen_orig_init = NULL;
    g_cdl_uiscreen_fallback_cfg = NULL;
    g_cdl_uiscreen_repaired = NULL;
    cdl_p_cf_source_create = NULL;
    cdl_p_cf_get_main = NULL;
    cdl_p_cf_copy_current_mode = NULL;
    cdl_p_cf_add_source = NULL;
    cdl_p_cf_remove_source = NULL;
    cdl_p_cf_source_signal = NULL;
    cdl_p_cf_source_invalidate = NULL;
    cdl_p_cf_wakeup = NULL;
    cdl_p_cf_retain = NULL;
    cdl_p_cf_release = NULL;
    cdl_p_cf_equal = NULL;
    g_cdl_cf_common_modes = NULL;
    g_cdl_cf_ready = 0;
    cdl_p_fbs_orig_init = NULL;
    cdl_p_fbs_orig_main_cfg = NULL;
    cdl_p_fbs_orig_main_ident = NULL;
    cdl_p_fbs_orig_connected = NULL;
    cdl_p_fbs_orig_cfg_for_ident = NULL;
    cdl_p_nsobject_init = NULL;
    g_cdl_fbs_installed = 0;
    g_cdl_fbs_fallback_logged = 0;
    g_cdl_fbs_retry_pending = 0;
    g_cdl_fbs_watcher_added = 0;
}

void cadisplay_link_test_reset(void) {
    cadisplay_link_test_configure(g_cdl_ops);
}

void *cadisplay_link_test_imp(const char *sel_name, int is_class) {
    void *sel;
    void *m;
    void *imp = NULL;
    if (!sel_name || !g_cdl_hooks_installed) return NULL;
    if (!cdl_p_sel_registerName) return NULL;
    sel = cdl_p_sel_registerName(sel_name);
    if (!sel || !g_cdl_link_class) return NULL;
    if (is_class) {
        if (!cdl_p_class_getClassMethod) return NULL;
        m = cdl_p_class_getClassMethod(g_cdl_link_class, sel);
    } else {
        if (!cdl_p_class_getInstanceMethod) return NULL;
        m = cdl_p_class_getInstanceMethod(g_cdl_link_class, sel);
    }
    if (!m) return NULL;
    /* The mock runtime exposes the current IMP through
     * method_getImplementation; on device this helper is test-only
     * and never called. Resolve it the same way as the rest. */
    {
        void *(*mgi)(void *) = (void *(*)(void *))cdl_sign_fn(cdl_dlsym("method_getImplementation"));
        if (!mgi) return NULL;
        imp = mgi(m);
    }
    return imp;
}
#endif
