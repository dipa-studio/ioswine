/*
 * present.c - lsk-side presenter client for the ioswine-surface protocol.
 *
 * Implements the fixed contract in present.h: connect to the abstract
 * socket @ioswine-surface, create a memfd double buffer, send HELLO +
 * memfd (SCM_RIGHTS), wait for READY, then PRESENT frames and feed
 * FRAME_DONE as the vsync source while TOUCH / KEY / FOCUS / INFO
 * messages land in the in-process event queue.
 *
 * Freestanding C11, no libc: all I/O is raw syscalls via linux.h.
 * The socket address, message header, ancillary data and poll
 * structures are defined locally (pw_ prefix) with the standard
 * Linux 64-bit layout, because no libc socket headers exist here.
 * No function pointers anywhere in this file.
 *
 * Receive path: bytes from the socket go through rx_feed(), which
 * assembles complete messages in g_rx and dispatches them. The same
 * rx_feed() backs the PRESENT_TEST feed hook used by the host test
 * to fuzz the parser without a socket.
 *
 * Failure model: present_init() either fully succeeds or leaves
 * nothing half-open (socket closed, memfd unmapped). A fatal error
 * after a successful init (disconnect, protocol error, server
 * ERROR, send failure) marks the connection dead and closes the
 * socket, but keeps the memfd mapped until present_shutdown() so
 * framebuffer pointers handed out earlier do not dangle.
 * present_init() after a dead connection does a full shutdown
 * first, then reconnects from scratch.
 */
#include "present.h"
#include "linux.h"
#include "protocol.h"

#include <stddef.h>
void *memcpy(void *, const void *, size_t);
void *memset(void *, int, size_t);
int memcmp(const void *, const void *, size_t);

#ifdef PRESENT_TEST
extern char *getenv(const char *name);
#else
/* Strong definition lives in init.c; weak fallback keeps standalone host
 * tests that compile present.c without init.c or PRESENT_TEST linkable. */
__attribute__((weak))
const char *lsk_getenv(const char *name) {
    (void)name;
    return NULL;
}
#endif

/* Active-presenter lifecycle notifications for haptics.c (076).
 * Strong symbols in libsystem_kernel.dylib (__APPLE__); weak on Linux ELF
 * host tests that compile present.c without haptics.c. */
#if defined(__APPLE__)
extern void fakeboard_note_visibility(uint32_t started);
extern void fakeboard_flush_visibility(void);
extern void haptics_on_presenter_ready(uint32_t ready_flags);
extern void haptics_on_presenter_disconnected(void);
extern void haptics_tick(void);
#else
__attribute__((weak)) void fakeboard_note_visibility(uint32_t started) { (void)started; }
__attribute__((weak)) void fakeboard_flush_visibility(void) {}
__attribute__((weak)) extern void haptics_on_presenter_ready(uint32_t ready_flags);
__attribute__((weak)) extern void haptics_on_presenter_disconnected(void);
__attribute__((weak)) extern void haptics_tick(void);
#endif

static void notify_haptics_ready(uint32_t ready_flags) {
#if defined(__APPLE__)
    haptics_on_presenter_ready(ready_flags);
#else
    if (haptics_on_presenter_ready) haptics_on_presenter_ready(ready_flags);
#endif
}

static void notify_haptics_disconnected(void) {
#if defined(__APPLE__)
    haptics_on_presenter_disconnected();
#else
    if (haptics_on_presenter_disconnected) haptics_on_presenter_disconnected();
#endif
}

static void notify_haptics_tick(void) {
#if defined(__APPLE__)
    haptics_tick();
#else
    if (haptics_tick) haptics_tick();
#endif
}

/* ------------------------------------------------------------------ */
/* Local constants (not in linux.h)                                     */
/* ------------------------------------------------------------------ */

/* memfd_create is 279 on arm64 (319 is x86_64). linux.h does not
 * define it, so it lives here. Host tests use host-shim-present/linux.h
 * which translates arm64 numbers to x86_64, except it maps 319 -> 319. */
#ifdef PRESENT_TEST
#define SYS_memfd_create 319
#else
#define SYS_memfd_create 279
#endif

#define AF_UNIX 1
#define SOCK_STREAM 1
#define SOL_SOCKET 1
#define SCM_RIGHTS 1
#define MSG_NOSIGNAL 0x4000
#define MSG_DONTWAIT 0x40
#define MFD_CLOEXEC 0x0001u
#define SHUT_RDWR 2
#define CLOCK_MONOTONIC 1
#define POLLIN 0x0001
#define PW_O_NONBLOCK 0x00000800
#define PW_O_CLOEXEC  0x00080000

/* Kernel error numbers used here (same on arm64 and x86_64). */
#define LINUX_EINTR 4
#define LINUX_EAGAIN 11

/* READY wait bound, in nanoseconds (5 s, per the protocol). */
#define READY_TIMEOUT_NS 5000000000LL

/* Largest single recvmsg chunk in the pump path. A full message is
 * at most ISWS_HEADER_SIZE + ISWS_MAX_PAYLOAD, assembled across
 * calls by rx_feed(). */
#define RX_CHUNK_SIZE 8192u

/* ------------------------------------------------------------------ */
/* Local wire structures (standard Linux 64-bit layout)                 */
/* ------------------------------------------------------------------ */

typedef struct {
    int64_t tv_sec;
    int64_t tv_nsec;
} pw_timespec_t;

typedef struct {
    int fd;
    short events;
    short revents;
} pw_pollfd_t;

typedef struct {
    unsigned short sun_family;
    char sun_path[108];
} pw_sockaddr_un_t;

typedef struct {
    void *iov_base;
    size_t iov_len;
} pw_iovec_t;

typedef struct {
    size_t cmsg_len;
    int cmsg_level;
    int cmsg_type;
} pw_cmsghdr_t;

typedef struct {
    void *msg_name;
    unsigned int msg_namelen;
    pw_iovec_t *msg_iov;
    size_t msg_iovlen;
    void *msg_control;
    size_t msg_controllen;
    int msg_flags;
} pw_msghdr_t;

#define PW_CMSG_ALIGN(len) \
    (((len) + sizeof(size_t) - 1u) & ~(sizeof(size_t) - 1u))
#define PW_CMSG_SPACE(len) \
    (PW_CMSG_ALIGN(sizeof(pw_cmsghdr_t)) + PW_CMSG_ALIGN(len))
#define PW_CMSG_LEN(len) \
    (PW_CMSG_ALIGN(sizeof(pw_cmsghdr_t)) + (len))
#define PW_CMSG_DATA(cmsg) \
    ((uint8_t *)(cmsg) + PW_CMSG_ALIGN(sizeof(pw_cmsghdr_t)))

/* Next header in a control buffer, or NULL when there is none.
 * Control data comes from the kernel, so it is well formed; the
 * length guard below is belt and braces only. */
static pw_cmsghdr_t *pw_cmsg_nxthdr(const pw_msghdr_t *mh,
                                    const pw_cmsghdr_t *cmsg) {
    uint8_t *next;
    uint8_t *end;
    if (cmsg->cmsg_len < sizeof(pw_cmsghdr_t)) return NULL;
    next = (uint8_t *)cmsg + PW_CMSG_ALIGN(cmsg->cmsg_len);
    end = (uint8_t *)mh->msg_control + mh->msg_controllen;
    if (next + (ptrdiff_t)PW_CMSG_ALIGN(sizeof(pw_cmsghdr_t)) > end)
        return NULL;
    return (pw_cmsghdr_t *)next;
}

/* ------------------------------------------------------------------ */
/* State                                                                */
/* ------------------------------------------------------------------ */

/* Non-lossy reply queue depth for guest document picker and Safari bridge
 * (never share the lossy touch queue so a touch flood cannot drop a result). */
#define PRESENT_DOCPICKER_QUEUE_LEN 8u
#define PRESENT_SAFARI_QUEUE_LEN    8u
#define PRESENT_AUTH_QUEUE_LEN      4u

/* 082 result mailboxes, indexed by present_bridge_kind_t. */
typedef enum {
    PRESENT_BRIDGE_FILE_EXPORT = 0,
    PRESENT_BRIDGE_SHARE,
    PRESENT_BRIDGE_PHOTO_PICK,
    PRESENT_BRIDGE_MEDIA_SAVE,
    PRESENT_BRIDGE_KINDS
} present_bridge_kind_t;

typedef struct {
    present_bridge_result_t slot[PRESENT_BRIDGE_QUEUE_LEN];
    uint32_t head;
    uint32_t len;
} present_bridge_queue_t;

typedef struct {
    int sock;               /* -1 when no socket is open */
    int mfd;                /* -1 when no memfd is open */
    int wake_r;             /* -1 or nonblocking pipe read end for event wakeup */
    int wake_w;             /* -1 or nonblocking pipe write end for event wakeup */
    uint8_t *mem;           /* NULL when unmapped */
    uint64_t mem_size;
    uint32_t width;
    uint32_t height;
    uint32_t stride;        /* width * 4 */
    uint64_t next_frame_id; /* frame id for the next PRESENT */
    int connected;          /* READY received, session live */
    int dead;               /* fatal error after init; socket closed */
    int ready;              /* READY received for this session */
    uint32_t peer_ready_flags; /* READY.flags advertised by server (076) */
    uint64_t session_gen;   /* nonzero while connected; monotonic across reconnects */
    int visibility_subscribed; /* only after SUBSCRIBE_VISIBILITY was sent */
    int64_t last_vsync_ns;  /* -1 until the first FRAME_DONE */
    uint64_t last_frame_id; /* (uint64_t)-1 until the first FRAME_DONE */
    uint64_t vsync_gen;     /* increments on every FRAME_DONE */
    isws_info_t last_info;  /* 0-filled until the first INFO */
    present_event_t queue[PRESENT_EVENT_QUEUE_LEN];
    uint32_t q_head;        /* index of the oldest event */
    uint32_t q_len;         /* events currently queued */
    uint64_t dropped;       /* events dropped because the queue was full */
    uint64_t touch_invalid; /* TOUCH payloads dropped as invalid (F1) */
    isws_docpicker_reply_t dp_queue[PRESENT_DOCPICKER_QUEUE_LEN];
    uint32_t dp_head;
    uint32_t dp_len;
    isws_safari_closed_t safari_queue[PRESENT_SAFARI_QUEUE_LEN];
    uint32_t safari_head;
    uint32_t safari_len;
    isws_auth_done_t auth_queue[PRESENT_AUTH_QUEUE_LEN];
    uint32_t auth_head;
    uint32_t auth_len;
    present_bridge_queue_t bridge[PRESENT_BRIDGE_KINDS];
} present_state_t;

static uint64_t g_session_gen_counter;
static uint64_t g_info_revision;

/* The contract promises -1 / (uint64_t)-1 for the vsync state
 * before any FRAME_DONE arrives, so the never-initialised state
 * must already carry those sentinels (plain zero-init would give
 * 0, which is a plausible vsync timestamp and frame id). The
 * socket and memfd start closed. */
static present_state_t g_s = {
    .sock = -1,
    .mfd = -1,
    .wake_r = -1,
    .wake_w = -1,
    .last_vsync_ns = -1,
    .last_frame_id = (uint64_t)-1
};

/* Guest lifetime, protected by g_lock. Losing or replacing a socket says
 * nothing about Activity visibility; the next subscription reconciles it. */
static isws_visibility_t g_visibility;

/* Spinlock protecting g_s and g_rx when a background touch reader
 * thread shares the presenter socket with ioswine_present_frame().
 * Never held across blocking ppoll(). */
static volatile int g_lock;

static void lock_acquire(void) {
    while (__atomic_exchange_n(&g_lock, 1, __ATOMIC_ACQUIRE) != 0) {
        while (__atomic_load_n(&g_lock, __ATOMIC_RELAXED) != 0) {
            /* spin */
        }
    }
}

static void lock_release(void) {
    __atomic_store_n(&g_lock, 0, __ATOMIC_RELEASE);
}

/* Receive assembly buffer: one message at most. */
static uint8_t g_rx[ISWS_HEADER_SIZE + ISWS_MAX_PAYLOAD];
static size_t g_rx_fill;        /* bytes buffered for the current message */
static uint32_t g_rx_len;       /* payload length once the header parsed */
static uint16_t g_rx_type;      /* message type once the header parsed */
static int g_rx_have_header;    /* header parsed for the current message */
static uint8_t g_rx_tmp[RX_CHUNK_SIZE];

/* Owned UTF-8 ring for queued ISWS_MSG_TEXT payloads so decoded events
 * never borrow g_rx across subsequent receives or queue shifts. One
 * extra slot beyond PRESENT_EVENT_QUEUE_LEN keeps the most recently
 * polled event's bytes intact even if a full burst arrives immediately. */
#define PRESENT_TEXT_SLOT_MAX  4096u
#define PRESENT_TEXT_RING_LEN  (PRESENT_EVENT_QUEUE_LEN + 1u)
static uint8_t g_text_ring[PRESENT_TEXT_RING_LEN][PRESENT_TEXT_SLOT_MAX];
static uint32_t g_text_next;

/* ------------------------------------------------------------------ */
/* 082 bridge mailboxes                                                 */
/* ------------------------------------------------------------------ */

static const uint32_t g_bridge_flags[PRESENT_BRIDGE_KINDS] = {
    ISWS_READY_FLAG_FILE_EXPORT,
    ISWS_READY_FLAG_SHARE,
    ISWS_READY_FLAG_PHOTO_PICK,
    ISWS_READY_FLAG_MEDIA_SAVE
};

static const uint16_t g_bridge_open_types[PRESENT_BRIDGE_KINDS] = {
    ISWS_MSG_FILE_EXPORT_OPEN,
    ISWS_MSG_SHARE_OPEN,
    ISWS_MSG_PHOTO_PICK_OPEN,
    ISWS_MSG_MEDIA_SAVE
};

/* Caller holds g_lock (or runs during single-threaded init). */
static void bridge_reset(void) {
    uint32_t k;
    for (k = 0; k < PRESENT_BRIDGE_KINDS; k++) {
        g_s.bridge[k].head = 0;
        g_s.bridge[k].len = 0;
    }
}

/* Mailbox index for a server -> client 082 result type, or -1. */
static int bridge_result_kind(uint16_t type) {
    switch (type) {
        case ISWS_MSG_FILE_EXPORT_RESULT: return PRESENT_BRIDGE_FILE_EXPORT;
        case ISWS_MSG_SHARE_RESULT:       return PRESENT_BRIDGE_SHARE;
        case ISWS_MSG_PHOTO_PICK_RESULT:  return PRESENT_BRIDGE_PHOTO_PICK;
        case ISWS_MSG_MEDIA_SAVE_RESULT:  return PRESENT_BRIDGE_MEDIA_SAVE;
        default:                          return -1;
    }
}

/* Every 082 body starts with a little-endian u64 request_id != 0. */
static int bridge_body_ok(uint16_t type, const uint8_t *body, size_t len) {
    uint32_t lo, hi;
    if (!body || !isws_bridge_payload_bounds(type, &lo, &hi)) return 0;
    if (len < lo || len > hi || len < 8u) return 0;
    return isws_rd_u64le(body) != 0u;
}

/* Caller holds g_lock. Returns 0, or -1 on a protocol error. */
static int bridge_dispatch(int kind, uint16_t type, const uint8_t *payload, uint32_t len) {
    present_bridge_queue_t *q = &g_s.bridge[kind];
    present_bridge_result_t *r;
    if (!bridge_body_ok(type, payload, len)) return -1;
    /* Never requested on this session: drop it, keep the session. */
    if ((g_s.peer_ready_flags & g_bridge_flags[kind]) == 0u || g_s.session_gen == 0u) return 0;
    if (q->len >= PRESENT_BRIDGE_QUEUE_LEN) {
        q->head = (q->head + 1u) % PRESENT_BRIDGE_QUEUE_LEN;
        q->len--;
    }
    r = &q->slot[(q->head + q->len) % PRESENT_BRIDGE_QUEUE_LEN];
    r->session_gen = g_s.session_gen;
    r->len = len;
    memcpy(r->body, payload, len);
    q->len++;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Small helpers                                                        */
/* ------------------------------------------------------------------ */

static int64_t now_ns(void) {
    pw_timespec_t ts;
    long r = sys3(SYS_clock_gettime, CLOCK_MONOTONIC, &ts, 0);
    if (r != 0) return 0;
    return ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

int64_t present_now_ns(void) {
    return now_ns();
}

/* Single source of truth for the presenter stride: tight, width * 4.
 * The wire protocol allows stride >= width * 4, but this client
 * always sends exactly width * 4, and the memfd layout (buffer 1 at
 * offset stride * height) is built on it. IOSurface bytes_per_row is
 * a different number (64-byte aligned) and is never used here. */
uint32_t present_stride_for_width(uint32_t width) {
    uint64_t stride;
    if (width == 0 || width > ISWS_MAX_WIDTH) return 0;
    stride = (uint64_t)width * 4u;
    if (stride > ISWS_MAX_STRIDE) return 0;
    return (uint32_t)stride;
}

static void close_fd(int *fd) {
    if (*fd >= 0) {
        sys1(SYS_close, *fd);
        *fd = -1;
    }
}

/* Full teardown: close the socket, unmap and close the memfd, reset
 * every field. Used by present_shutdown() and by the failure path of
 * present_init(). Caller holds g_lock (or runs during single-threaded init). */
static void teardown(void) {
    if (g_s.sock >= 0) {
        sys2(SYS_shutdown, g_s.sock, SHUT_RDWR);
    }
    close_fd(&g_s.sock);
    close_fd(&g_s.wake_w);
    close_fd(&g_s.wake_r);
    if (g_s.mem != NULL) {
        sys_munmap(g_s.mem, (size_t)g_s.mem_size);
        g_s.mem = NULL;
    }
    close_fd(&g_s.mfd);
    g_s.mem_size = 0;
    g_s.width = 0;
    g_s.height = 0;
    g_s.stride = 0;
    g_s.next_frame_id = 0;
    __atomic_store_n(&g_s.connected, 0, __ATOMIC_RELEASE);
    g_s.dead = 0;
    g_s.ready = 0;
    g_s.peer_ready_flags = 0;
    g_s.session_gen = 0;
    g_s.visibility_subscribed = 0;
    g_s.last_vsync_ns = -1;
    g_s.last_frame_id = (uint64_t)-1;
    g_s.vsync_gen = 0;
    memset(&g_s.last_info, 0, sizeof(g_s.last_info));
    g_s.q_head = 0;
    g_s.q_len = 0;
    g_s.dropped = 0;
    g_s.dp_head = 0;
    g_s.dp_len = 0;
    g_s.safari_head = 0;
    g_s.safari_len = 0;
    g_s.auth_head = 0;
    g_s.auth_len = 0;
    bridge_reset();
    g_rx_fill = 0;
    g_rx_len = 0;
    g_rx_type = 0;
    g_rx_have_header = 0;
    g_text_next = 0;
}

/* Mark the session dead after a fatal error: close the socket so
 * nothing is left half-open, but keep the memfd mapped until
 * present_shutdown() so outstanding framebuffer pointers stay valid.
 * Returns -1 for convenience. Caller holds g_lock. */
static int mark_dead(void) {
    if (g_s.sock >= 0) {
        sys2(SYS_shutdown, g_s.sock, SHUT_RDWR);
    }
    close_fd(&g_s.sock);
    close_fd(&g_s.wake_w);
    __atomic_store_n(&g_s.connected, 0, __ATOMIC_RELEASE);
    g_s.session_gen = 0;
    g_s.dead = 1;
    return -1;
}

static int live(void) {
    return g_s.connected && !g_s.dead && g_s.sock >= 0;
}

/* ------------------------------------------------------------------ */
/* Event queue                                                          */
/* ------------------------------------------------------------------ */

/* [present] geometry log (019 lane 10 contract, extended 020): on the
 * first INFO, and whenever the mapping changes, log the whole chain
 * so a black bar or wrong scale can be diagnosed from the device log
 * alone:
 * "[present] geometry screen=<WxH> client=<WxH> scale=<S>
 *  offset=<X>,<Y> hello=<WxH> stride=<N>"
 * screen/client/scale/offset come from the INFO mapping; hello is
 * the session size from the last HELLO and stride is the memfd row
 * stride (width * 4). The line is re-logged when any of these
 * change. Scale prints with two decimals; offsets round to whole
 * screen pixels (never negative under aspect-fit; clamped to 0).
 * Written straight to fd 2: present.c has no log_fn op. */
static void present_log_u32(char *buf, size_t *pos, size_t cap, uint32_t v) {
    char rev[12];
    size_t rn = 0;
    if (v == 0) {
        if (*pos < cap) buf[(*pos)++] = '0';
        return;
    }
    while (v > 0 && rn < sizeof(rev)) {
        rev[rn++] = (char)('0' + (v % 10));
        v /= 10;
    }
    while (rn > 0 && *pos < cap) buf[(*pos)++] = rev[--rn];
}

static void present_log_str(char *buf, size_t *pos, size_t cap,
                            const char *s) {
    while (*s && *pos < cap) buf[(*pos)++] = *s++;
}

static void present_log_geometry(const isws_info_t *in) {
    static isws_info_t logged;
    static uint32_t logged_hello_w;
    static uint32_t logged_hello_h;
    static uint32_t logged_stride;
    static int have_logged;
    char buf[192];
    size_t pos = 0;
    uint32_t scale_whole;
    uint32_t scale_frac;
    uint32_t off_x;
    uint32_t off_y;
    if (have_logged && logged.screen_w == in->screen_w &&
        logged.screen_h == in->screen_h &&
        logged.client_w == in->client_w &&
        logged.client_h == in->client_h && logged.scale == in->scale &&
        logged.offset_x == in->offset_x &&
        logged.offset_y == in->offset_y &&
        logged_hello_w == g_s.width && logged_hello_h == g_s.height &&
        logged_stride == g_s.stride) {
        return;
    }
    logged = *in;
    logged_hello_w = g_s.width;
    logged_hello_h = g_s.height;
    logged_stride = g_s.stride;
    have_logged = 1;
    present_log_str(buf, &pos, sizeof(buf) - 1, "[present] geometry screen=");
    present_log_u32(buf, &pos, sizeof(buf) - 1, in->screen_w);
    if (pos < sizeof(buf) - 1) buf[pos++] = 'x';
    present_log_u32(buf, &pos, sizeof(buf) - 1, in->screen_h);
    present_log_str(buf, &pos, sizeof(buf) - 1, " client=");
    present_log_u32(buf, &pos, sizeof(buf) - 1, in->client_w);
    if (pos < sizeof(buf) - 1) buf[pos++] = 'x';
    present_log_u32(buf, &pos, sizeof(buf) - 1, in->client_h);
    present_log_str(buf, &pos, sizeof(buf) - 1, " scale=");
    scale_whole = (uint32_t)in->scale;
    scale_frac = (uint32_t)((in->scale - (float)scale_whole) * 100.0f + 0.5f);
    if (scale_frac >= 100) {
        scale_whole++;
        scale_frac -= 100;
    }
    present_log_u32(buf, &pos, sizeof(buf) - 1, scale_whole);
    if (pos < sizeof(buf) - 1) buf[pos++] = '.';
    if (scale_frac < 10 && pos < sizeof(buf) - 1) buf[pos++] = '0';
    present_log_u32(buf, &pos, sizeof(buf) - 1, scale_frac);
    present_log_str(buf, &pos, sizeof(buf) - 1, " offset=");
    off_x = in->offset_x < 0.0f ? 0 : (uint32_t)(in->offset_x + 0.5f);
    off_y = in->offset_y < 0.0f ? 0 : (uint32_t)(in->offset_y + 0.5f);
    present_log_u32(buf, &pos, sizeof(buf) - 1, off_x);
    if (pos < sizeof(buf) - 1) buf[pos++] = ',';
    present_log_u32(buf, &pos, sizeof(buf) - 1, off_y);
    present_log_str(buf, &pos, sizeof(buf) - 1, " hello=");
    present_log_u32(buf, &pos, sizeof(buf) - 1, g_s.width);
    if (pos < sizeof(buf) - 1) buf[pos++] = 'x';
    present_log_u32(buf, &pos, sizeof(buf) - 1, g_s.height);
    present_log_str(buf, &pos, sizeof(buf) - 1, " stride=");
    present_log_u32(buf, &pos, sizeof(buf) - 1, g_s.stride);
    if (pos < sizeof(buf) - 1) buf[pos++] = '\n';
    (void)sys_write(2, buf, pos);
}

static void queue_push(const present_event_t *ev) {
    uint32_t idx;
    if (g_s.q_len >= PRESENT_EVENT_QUEUE_LEN) {
        /* Full: evict the oldest MOVE first so state transitions
         * (DOWN / UP / CANCEL, KEY / TEXT / FOCUS) are never lost to
         * a MOVE flood. If an incoming MOVE hits a queue whose head is
         * a redundant INFO (g_s.last_info is already updated), keep
         * FIFO eviction of that INFO (pinned by test_many_touches).
         * If zero MOVEs remain in the queue, drop an incoming MOVE
         * rather than evicting a state transition; for a transition,
         * fall back to evicting the oldest entry so the newest UP or
         * CANCEL still lands. */
        int incoming_is_move =
            (ev->kind == PRESENT_EV_TOUCH &&
             ev->u.touch.action == ISWS_TOUCH_MOVE);
        uint32_t drop_off = g_s.q_len;
        uint32_t off;
        if (incoming_is_move &&
            g_s.queue[g_s.q_head].kind == PRESENT_EV_INFO) {
            drop_off = 0;
        } else {
            for (off = 0; off < g_s.q_len; off++) {
                uint32_t at = (g_s.q_head + off) % PRESENT_EVENT_QUEUE_LEN;
                if (g_s.queue[at].kind == PRESENT_EV_TOUCH &&
                    g_s.queue[at].u.touch.action == ISWS_TOUCH_MOVE) {
                    drop_off = off;
                    break;
                }
            }
        }
        if (drop_off < g_s.q_len) {
            /* Remove the chosen slot, shifting later events one slot
             * toward the head to keep the queue ordered. */
            if (drop_off == 0) {
                g_s.q_head = (g_s.q_head + 1) % PRESENT_EVENT_QUEUE_LEN;
            } else {
                for (off = drop_off; off + 1 < g_s.q_len; off++) {
                    uint32_t dst = (g_s.q_head + off) % PRESENT_EVENT_QUEUE_LEN;
                    uint32_t src = (g_s.q_head + off + 1) % PRESENT_EVENT_QUEUE_LEN;
                    g_s.queue[dst] = g_s.queue[src];
                }
            }
            g_s.q_len--;
        } else if (incoming_is_move) {
            /* Zero MOVEs left in the queue: drop the incoming MOVE so
             * queued DOWN/UP/CANCEL/KEY/TEXT/FOCUS transitions stay intact. */
            g_s.dropped++;
            return;
        } else {
            g_s.q_head = (g_s.q_head + 1) % PRESENT_EVENT_QUEUE_LEN;
            g_s.q_len--;
        }
        g_s.dropped++;
    }
    idx = (g_s.q_head + g_s.q_len) % PRESENT_EVENT_QUEUE_LEN;
    g_s.queue[idx] = *ev;
    g_s.q_len++;
    if (g_s.q_len == 1 && g_s.wake_w >= 0) {
        uint8_t b = 1;
        (void)sys3(SYS_write, g_s.wake_w, (long)&b, 1);
    }
}

/* ------------------------------------------------------------------ */
/* Message dispatch                                                     */
/* ------------------------------------------------------------------ */

/* Dispatch one complete message. Returns 0, or -1 on a protocol
 * error (bad payload, unknown type, client-to-server type from the
 * server) or on ERROR from the server. */
static int dispatch(uint16_t type, const uint8_t *payload, uint32_t len) {
    present_event_t ev;
    switch (type) {
        case ISWS_MSG_READY: {
            isws_ready_t r;
            if (isws_decode_ready(payload, len, &r) != 0) return -1;
            if (r.version != ISWS_VERSION) return -1;
            if (r.max_in_flight == 0 ||
                r.max_in_flight > ISWS_MAX_IN_FLIGHT) return -1;
            g_s.peer_ready_flags = r.flags;
            g_s.ready = 1;
            return 0;
        }
        case ISWS_MSG_FRAME_DONE: {
            isws_frame_done_t d;
            if (isws_decode_frame_done(payload, len, &d) != 0) return -1;
            /* status 1 (dropped) still counts as an ack: the buffer
             * may be reused immediately, and the vsync it carries
             * is the latest one the server reported. */
            g_s.last_frame_id = d.frame_id;
            g_s.last_vsync_ns = d.vsync_ns;
            g_s.vsync_gen++;
            return 0;
        }
        case ISWS_MSG_TOUCH: {
            isws_touch_t t;
            if (isws_decode_touch(payload, len, &t) != 0) {
                /* A single invalid TOUCH payload used to kill the
                 * whole session: dispatch returned -1, rx_feed left
                 * the assembler holding the failed message, and every
                 * later pump re-dispatched it and failed again, so no
                 * further message of any kind was ever processed. A
                 * bad payload is a sender bug, not stream corruption
                 * (the header already validated), so drop just this
                 * message, count it, and keep the session alive. */
                g_s.touch_invalid++;
                return 0;
            }
            ev.kind = PRESENT_EV_TOUCH;
            ev.u.touch = t;
            queue_push(&ev);
            return 0;
        }
        case ISWS_MSG_KEY: {
            isws_key_t k;
            if (isws_decode_key(payload, len, &k) != 0) return -1;
            ev.kind = PRESENT_EV_KEY;
            ev.u.key = k;
            queue_push(&ev);
            return 0;
        }
        case ISWS_MSG_TEXT: {
            isws_text_t t;
            if (isws_decode_text(payload, len, &t) != 0) return -1;
            if (t.utf8_len > PRESENT_TEXT_SLOT_MAX) {
                g_s.dropped++;
                return 0;
            }
            if (t.utf8_len > 0) {
                uint32_t slot = g_text_next;
                g_text_next = (g_text_next + 1u) % PRESENT_TEXT_RING_LEN;
                memcpy(g_text_ring[slot], t.utf8, t.utf8_len);
                t.utf8 = g_text_ring[slot];
            }
            ev.kind = PRESENT_EV_TEXT;
            ev.u.text = t;
            queue_push(&ev);
            return 0;
        }
        case ISWS_MSG_INFO: {
            isws_info_t in;
            if (isws_decode_info(payload, len, &in) != 0) return -1;
            g_s.last_info = in;
            ++g_info_revision;
            present_log_geometry(&in);
            ev.kind = PRESENT_EV_INFO;
            ev.u.info = in;
            queue_push(&ev);
            return 0;
        }
        case ISWS_MSG_FOCUS: {
            isws_focus_t f;
            if (isws_decode_focus(payload, len, &f) != 0) return -1;
            ev.kind = PRESENT_EV_FOCUS;
            ev.u.focus = f;
            queue_push(&ev);
            return 0;
        }
        case ISWS_MSG_VISIBILITY: {
            isws_visibility_t snapshot;
            if (!g_s.visibility_subscribed || isws_decode_visibility(payload, len, &snapshot) != 0)
                return -1;
            int changed = isws_apply_visibility(&g_visibility, &snapshot);
            if (changed > 0) fakeboard_note_visibility(g_visibility.state);
            return changed < 0 ? -1 : 0;
        }
        case ISWS_MSG_DOCPICKER_REPLY: {
            isws_docpicker_reply_t r;
            uint32_t idx;
            if (isws_decode_docpicker_reply(payload, len, &r) != 0) return -1;
            if (g_s.dp_len >= PRESENT_DOCPICKER_QUEUE_LEN) {
                g_s.dp_head = (g_s.dp_head + 1u) % PRESENT_DOCPICKER_QUEUE_LEN;
                g_s.dp_len--;
            }
            idx = (g_s.dp_head + g_s.dp_len) % PRESENT_DOCPICKER_QUEUE_LEN;
            g_s.dp_queue[idx] = r;
            g_s.dp_len++;
            return 0;
        }
        case ISWS_MSG_SAFARI_CLOSED: {
            isws_safari_closed_t c;
            uint32_t idx;
            if (isws_decode_safari_closed(payload, len, &c) != 0) return -1;
            if (g_s.safari_len >= PRESENT_SAFARI_QUEUE_LEN) {
                g_s.safari_head = (g_s.safari_head + 1u) % PRESENT_SAFARI_QUEUE_LEN;
                g_s.safari_len--;
            }
            idx = (g_s.safari_head + g_s.safari_len) % PRESENT_SAFARI_QUEUE_LEN;
            g_s.safari_queue[idx] = c;
            g_s.safari_len++;
            return 0;
        }
        case ISWS_MSG_AUTH_DONE: {
            isws_auth_done_t d;
            uint32_t idx;
            if (isws_decode_auth_done(payload, len, &d) != 0) return -1;
            if ((g_s.peer_ready_flags & ISWS_READY_FLAG_AUTH_TAB) == 0u) return 0;
            if (g_s.auth_len >= PRESENT_AUTH_QUEUE_LEN) {
                g_s.auth_head = (g_s.auth_head + 1u) % PRESENT_AUTH_QUEUE_LEN;
                g_s.auth_len--;
            }
            idx = (g_s.auth_head + g_s.auth_len) % PRESENT_AUTH_QUEUE_LEN;
            g_s.auth_queue[idx] = d;
            g_s.auth_len++;
            return 0;
        }
        case ISWS_MSG_FILE_EXPORT_RESULT:
        case ISWS_MSG_SHARE_RESULT:
        case ISWS_MSG_PHOTO_PICK_RESULT:
        case ISWS_MSG_MEDIA_SAVE_RESULT:
            return bridge_dispatch(bridge_result_kind(type), type, payload, len);
        case ISWS_MSG_ERROR: {
            uint32_t code;
            const uint8_t *msg;
            size_t msg_len;
            if (isws_decode_error(payload, len, &code, &msg, &msg_len) != 0)
                return -1;
            /* Any ERROR from the server is fatal for the session. */
            return -1;
        }
        default:
            /* Unknown type, or a client-to-server type (HELLO /
             * PRESENT / GOODBYE) sent by the server. */
            return -1;
    }
}

/* Feed bytes into the receive assembler. Assembles complete
 * messages and dispatches each. Returns 0, or -1 on a protocol
 * error (bad magic, oversize length, bad payload, unknown type,
 * server ERROR). On -1 the assembler state is left as-is; the
 * caller tears the session down. */
static int rx_feed(const uint8_t *data, size_t len) {
    while (len > 0) {
        size_t want;
        size_t take;
        if (!g_rx_have_header) {
            want = ISWS_HEADER_SIZE - g_rx_fill;
        } else {
            want = ISWS_HEADER_SIZE + g_rx_len - g_rx_fill;
        }
        take = len < want ? len : want;
        memcpy(g_rx + g_rx_fill, data, take);
        g_rx_fill += take;
        data += take;
        len -= take;
        if (!g_rx_have_header && g_rx_fill == ISWS_HEADER_SIZE) {
            uint16_t type;
            uint16_t flags;
            uint32_t plen;
            if (isws_decode_header(g_rx, ISWS_HEADER_SIZE, &type, &flags,
                                   &plen) != 0)
                return -1;
            if (type == ISWS_MSG_VISIBILITY && flags != 0) return -1;
            if (type == ISWS_MSG_DOCPICKER_REPLY && flags != 0) return -1;
            if (type == ISWS_MSG_SAFARI_CLOSED && flags != 0) return -1;
            if (type == ISWS_MSG_AUTH_DONE && flags != 0) return -1;
            if (bridge_result_kind(type) >= 0 && flags != 0) return -1;
            if (!isws_payload_len_ok(type, plen)) return -1;
            g_rx_type = type;
            g_rx_len = plen;
            g_rx_have_header = 1;
        }
        if (g_rx_have_header &&
            g_rx_fill == ISWS_HEADER_SIZE + g_rx_len) {
            if (dispatch(g_rx_type, g_rx + ISWS_HEADER_SIZE, g_rx_len) != 0)
                return -1;
            g_rx_fill = 0;
            g_rx_len = 0;
            g_rx_type = 0;
            g_rx_have_header = 0;
        }
    }
    return 0;
}

#ifdef PRESENT_TEST
/* Host-test hook: feed bytes straight into the receive assembler
 * without a socket, so the parser can be fuzzed without reconnects.
 * Only compiled into the host test build (-DPRESENT_TEST); the NDK
 * build never defines it. Returns 0, or -1 on a protocol error. */
int present_test_feed(const uint8_t *data, size_t len) {
    return rx_feed(data, len);
}

/* Host-test hook: reset the receive assembler and the event queue
 * between fuzz iterations. */
void present_test_reset_rx(void) {
    g_rx_fill = 0;
    g_rx_len = 0;
    g_rx_type = 0;
    g_rx_have_header = 0;
    g_text_next = 0;
    g_s.q_head = 0;
    g_s.q_len = 0;
    g_s.dropped = 0;
    g_s.touch_invalid = 0;
    g_s.dp_head = 0;
    g_s.dp_len = 0;
    g_s.safari_head = 0;
    g_s.safari_len = 0;
    g_s.auth_head = 0;
    g_s.auth_len = 0;
    bridge_reset();
}

/* Host-test hook: override the abstract socket name used by
 * present_init (default ISWS_SOCKET_NAME). Concurrent test processes
 * share the abstract socket namespace, so without a per-process name
 * two test runs cross-wire: one process's client connects to the
 * other's fake server, the server closes on the unexpected message,
 * and the client session dies spuriously. Only in the host test
 * build; the NDK build never defines it. */
static char g_test_socket_name[64];
static size_t g_test_socket_name_len = 0;

void present_test_set_socket_name(const char *name) {
    size_t i = 0;
    if (name == NULL) {
        g_test_socket_name_len = 0;
        return;
    }
    while (name[i] != '\0' && i < sizeof(g_test_socket_name) - 1) {
        g_test_socket_name[i] = name[i];
        i++;
    }
    g_test_socket_name[i] = '\0';
    g_test_socket_name_len = i;
}
#endif /* PRESENT_TEST */

/* One non-blocking recvmsg into the assembler. Returns 0 when data
 * was processed or nothing was available, -1 on EOF, a socket
 * error, or a protocol error (including any fd arriving via
 * SCM_RIGHTS: the server must never send one). Caller holds g_lock. */
static int rx_read_once(void) {
    pw_iovec_t iov;
    uint8_t cbuf[PW_CMSG_SPACE(sizeof(int))];
    pw_msghdr_t mh;
    long n;
    iov.iov_base = g_rx_tmp;
    iov.iov_len = sizeof(g_rx_tmp);
    memset(&mh, 0, sizeof(mh));
    mh.msg_iov = &iov;
    mh.msg_iovlen = 1;
    mh.msg_control = cbuf;
    mh.msg_controllen = sizeof(cbuf);
    n = sys3(SYS_recvmsg, g_s.sock, &mh, MSG_DONTWAIT);
    if (n == 0) return -1; /* EOF: server closed the connection */
    if (n < 0) {
        if (n == -LINUX_EINTR || n == -LINUX_EAGAIN) return 0;
        return -1;
    }
    /* Any ancillary data is a protocol error. The server never sends
     * an fd; close any that arrives so nothing leaks. */
    if (mh.msg_controllen > 0) {
        pw_cmsghdr_t *c = (pw_cmsghdr_t *)mh.msg_control;
        if (mh.msg_controllen >= sizeof(pw_cmsghdr_t)) {
            while (c != NULL) {
                if (c->cmsg_level == SOL_SOCKET &&
                    c->cmsg_type == SCM_RIGHTS) {
                    int fd;
                    memcpy(&fd, PW_CMSG_DATA(c), sizeof(fd));
                    if (fd >= 0) sys1(SYS_close, fd);
                    return -1;
                }
                c = pw_cmsg_nxthdr(&mh, c);
            }
        }
    }
    return rx_feed(g_rx_tmp, (size_t)n);
}

/* Poll the socket once with a timeout, then read and dispatch what
 * arrived. timeout_ns < 0 waits forever, 0 polls once. Returns 0
 * when data was processed (or nothing arrived without an error),
 * 1 on timeout, -1 on a fatal error or disconnect. */
static int rx_poll(int64_t timeout_ns) {
    pw_pollfd_t pfd;
    pw_timespec_t ts;
    pw_timespec_t *tsp = NULL;
    long r;
    if (timeout_ns >= 0) {
        ts.tv_sec = timeout_ns / 1000000000LL;
        ts.tv_nsec = timeout_ns % 1000000000LL;
        tsp = &ts;
    }
    pfd.fd = g_s.sock;
    pfd.events = POLLIN;
    pfd.revents = 0;
    r = sys5(SYS_ppoll, &pfd, 1, tsp, 0, 0);
    if (r == 0) return 1; /* timeout */
    if (r < 0) {
        if (r == -LINUX_EINTR) return 0; /* caller retries with fresh time */
        return -1;
    }
    return rx_read_once();
}

/* ------------------------------------------------------------------ */
/* Sending                                                              */
/* ------------------------------------------------------------------ */

/* Send a whole buffer over fd (blocking). Returns 0, -1. */
static int send_all_fd(int fd, const uint8_t *buf, size_t len) {
    while (len > 0) {
        pw_iovec_t iov;
        pw_msghdr_t mh;
        long n;
        iov.iov_base = (void *)buf;
        iov.iov_len = len;
        memset(&mh, 0, sizeof(mh));
        mh.msg_iov = &iov;
        mh.msg_iovlen = 1;
        n = sys3(SYS_sendmsg, fd, &mh, MSG_NOSIGNAL);
        if (n < 0) {
            if (n == -LINUX_EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        buf += (size_t)n;
        len -= (size_t)n;
    }
    return 0;
}

/* Send a whole buffer over the session socket. Returns 0, -1. */
static int send_all(const uint8_t *buf, size_t len) {
    return send_all_fd(g_s.sock, buf, len);
}

/* Send one message: 12-byte header + payload, in a single sendmsg
 * when it fits (it always does: payloads are at most 272 bytes).
 * Returns 0, -1. */
static int send_msg(uint16_t type, const uint8_t *payload, uint32_t len) {
    uint8_t hdr[ISWS_HEADER_SIZE];
    isws_encode_header(hdr, type, 0, len);
    for (;;) {
        pw_iovec_t iov[2];
        pw_msghdr_t mh;
        long n;
        size_t sent;
        iov[0].iov_base = hdr;
        iov[0].iov_len = sizeof(hdr);
        iov[1].iov_base = (void *)payload;
        iov[1].iov_len = len;
        memset(&mh, 0, sizeof(mh));
        mh.msg_iov = iov;
        mh.msg_iovlen = len > 0 ? 2 : 1;
        n = sys3(SYS_sendmsg, g_s.sock, &mh, MSG_NOSIGNAL);
        if (n < 0) {
            /* EINTR before any byte was sent: retry the whole message. */
            if (n == -LINUX_EINTR) continue;
            return -1;
        }
        sent = (size_t)n;
        if (sent >= sizeof(hdr) + len) return 0;
        /* Short send on a stream socket is possible in theory;
         * finish the remainder with plain sends (the header and
         * payload are already framed, and this message carries no
         * ancillary data). */
        if (sent < sizeof(hdr)) {
            if (send_all(hdr + sent, sizeof(hdr) - sent) != 0) return -1;
            if (len > 0 && send_all(payload, len) != 0) return -1;
        } else if (len > 0) {
            size_t off = sent - sizeof(hdr);
            if (send_all(payload + off, len - (uint32_t)off) != 0) return -1;
        }
        return 0;
    }
}

/* ------------------------------------------------------------------ */
/* Lifecycle                                                            */
/* ------------------------------------------------------------------ */

/* Wait for READY, dispatching any other messages that arrive first
 * (INFO may precede nothing, but be liberal). Bounded at timeout_ns.
 * Returns 0 on READY, -1 on timeout, error, disconnect or ERROR. */
static int wait_for_ready(int64_t timeout_ns) {
    int64_t deadline = now_ns() + timeout_ns;
    for (;;) {
        int64_t remain;
        int r;
        if (g_s.ready) return 0;
        remain = deadline - now_ns();
        if (remain <= 0) return -1;
        r = rx_poll(remain);
        if (r < 0) return -1;
        if (r == 1) return -1; /* timeout */
    }
}

int present_init_timeout(uint32_t width, uint32_t height, int ready_timeout_ms) {
    isws_hello_t hello;
    uint64_t mem_size;
    int sock = -1;
    int mfd = -1;
    uint8_t *mem = NULL;
    pw_sockaddr_un_t addr;
    size_t addr_len;
    uint8_t hbuf[ISWS_HELLO_PAYLOAD_SIZE];
    size_t hn;
    uint8_t hdr[ISWS_HEADER_SIZE];
    pw_iovec_t iov[2];
    uint8_t cbuf[PW_CMSG_SPACE(sizeof(int))];
    pw_msghdr_t mh;
    pw_cmsghdr_t *c;
    long n;

    /* A live session is replaced: shut it down first so a second
     * init never leaves two sockets or two memfds behind. */
    lock_acquire();
    if (g_s.sock >= 0 || g_s.mem != NULL) teardown();
    lock_release();

    hello.version = ISWS_VERSION;
    hello.width = width;
    hello.height = height;
    hello.stride = present_stride_for_width(width);
    hello.format = ISWS_FORMAT_BGRA8888_PREMUL;
    hello.flags = 0;
    if (hello.stride == 0 ||
        isws_validate_hello(&hello) != ISWS_ERR_NONE) return -1;
    mem_size = isws_memfd_size(&hello);
    if (mem_size == 0) return -1;

    sock = (int)sys3(SYS_socket, AF_UNIX, SOCK_STREAM, 0);
    if (sock < 0) return -1;

    {
        const char *sock_name = ISWS_SOCKET_NAME;
        size_t sock_name_len = sizeof(ISWS_SOCKET_NAME) - 1;
#ifdef PRESENT_TEST
        const char *env_sock = getenv("IOSWINE_SURFACE_SOCKET");
#else
        const char *env_sock = lsk_getenv("IOSWINE_SURFACE_SOCKET");
#endif
        if (env_sock != NULL && env_sock[0] != '\0') {
            size_t elen = 0;
            while (env_sock[elen] != '\0' &&
                   elen < sizeof(addr.sun_path) - 1) {
                elen++;
            }
            if (env_sock[elen] != '\0') {
                sys1(SYS_close, sock);
                return -1;
            }
            sock_name = env_sock;
            sock_name_len = elen;
        }
#ifdef PRESENT_TEST
        if (g_test_socket_name_len > 0) {
            sock_name = g_test_socket_name;
            sock_name_len = g_test_socket_name_len;
        }
#endif
        memset(&addr, 0, sizeof(addr));
        addr.sun_family = AF_UNIX;
        addr.sun_path[0] = '\0';
        memcpy(addr.sun_path + 1, sock_name, sock_name_len);
        addr_len = (size_t)((char *)&addr.sun_path - (char *)&addr) + 1 +
                   sock_name_len;
    }
    if (sys3(SYS_connect, sock, &addr, (long)addr_len) != 0) {
        sys1(SYS_close, sock);
        return -1;
    }

    mfd = (int)sys2(SYS_memfd_create, "ioswine-surface", MFD_CLOEXEC);
    if (mfd < 0) {
        sys1(SYS_close, sock);
        return -1;
    }
    if (sys2(SYS_ftruncate, mfd, (long)mem_size) != 0) {
        sys1(SYS_close, mfd);
        sys1(SYS_close, sock);
        return -1;
    }
    mem = (uint8_t *)sys6(SYS_mmap, 0, (long)mem_size,
                           PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0);
    if ((long)mem < 0) {
        sys1(SYS_close, mfd);
        sys1(SYS_close, sock);
        return -1;
    }
    /* A newly created, extended memfd is already zero-filled. Leave its
     * pages untouched: GPU-only clients use HELLO solely for input/INFO. */

    /* HELLO + memfd in one sendmsg with SCM_RIGHTS. */
    hn = isws_encode_hello(hbuf, sizeof(hbuf), &hello);
    isws_encode_header(hdr, ISWS_MSG_HELLO, 0, (uint32_t)hn);
    iov[0].iov_base = hdr;
    iov[0].iov_len = sizeof(hdr);
    iov[1].iov_base = hbuf;
    iov[1].iov_len = hn;
    memset(&mh, 0, sizeof(mh));
    mh.msg_iov = iov;
    mh.msg_iovlen = 2;
    mh.msg_control = cbuf;
    mh.msg_controllen = sizeof(cbuf);
    c = (pw_cmsghdr_t *)cbuf;
    c->cmsg_len = PW_CMSG_LEN(sizeof(int));
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    memcpy(PW_CMSG_DATA(c), &mfd, sizeof(mfd));
    n = sys3(SYS_sendmsg, sock, &mh, MSG_NOSIGNAL);
    if (n < 0) {
        sys_munmap(mem, (size_t)mem_size);
        sys1(SYS_close, mfd);
        sys1(SYS_close, sock);
        return -1;
    }
    if ((size_t)n < sizeof(hdr) + hn) {
        /* Short send: finish the rest with plain sends. The fd
         * already travelled with the first chunk, so the remainder
         * carries no ancillary data. */
        size_t sent = (size_t)n;
        int bad = 0;
        if (sent < sizeof(hdr)) {
            uint8_t tail[ISWS_HEADER_SIZE + ISWS_HELLO_PAYLOAD_SIZE];
            size_t tlen = 0;
            size_t hleft = sizeof(hdr) - sent;
            memcpy(tail, hdr + sent, hleft);
            tlen += hleft;
            memcpy(tail + tlen, hbuf, hn);
            tlen += hn;
            if (send_all_fd(sock, tail, tlen) != 0) bad = 1;
        } else {
            size_t off = sent - sizeof(hdr);
            if (send_all_fd(sock, hbuf + off, hn - off) != 0) bad = 1;
        }
        if (bad) {
            sys_munmap(mem, (size_t)mem_size);
            sys1(SYS_close, mfd);
            sys1(SYS_close, sock);
            return -1;
        }
    }

    /* Commit the state (connected stays 0 until READY arrives so any
     * background reader waits), then wait for READY. */
    int wake_fds[2] = {-1, -1};
    if (sys2(SYS_pipe2, (long)wake_fds, PW_O_NONBLOCK | PW_O_CLOEXEC) != 0) {
        wake_fds[0] = -1;
        wake_fds[1] = -1;
    }
    lock_acquire();
    g_s.sock = sock;
    g_s.mfd = mfd;
    g_s.wake_r = wake_fds[0];
    g_s.wake_w = wake_fds[1];
    g_s.mem = mem;
    g_s.mem_size = mem_size;
    g_s.width = width;
    g_s.height = height;
    g_s.stride = present_stride_for_width(width);
    g_s.next_frame_id = 0;
    __atomic_store_n(&g_s.connected, 0, __ATOMIC_RELEASE);
    g_s.dead = 0;
    g_s.ready = 0;
    g_s.peer_ready_flags = 0;
    g_s.last_vsync_ns = -1;
    g_s.last_frame_id = (uint64_t)-1;
    g_s.vsync_gen = 0;
    memset(&g_s.last_info, 0, sizeof(g_s.last_info));
    g_s.q_head = 0;
    g_s.q_len = 0;
    g_s.dropped = 0;
    g_s.dp_head = 0;
    g_s.dp_len = 0;
    g_s.safari_head = 0;
    g_s.safari_len = 0;
    g_s.auth_head = 0;
    g_s.auth_len = 0;
    bridge_reset();
    g_rx_fill = 0;
    g_rx_len = 0;
    g_rx_type = 0;
    g_rx_have_header = 0;
    g_text_next = 0;
    lock_release();

    {
        int64_t timeout_ns = ready_timeout_ms < 0
            ? READY_TIMEOUT_NS
            : (int64_t)ready_timeout_ms * 1000000LL;
        if (wait_for_ready(timeout_ns) != 0) {
            lock_acquire();
            teardown();
            lock_release();
            return -1;
        }
    }
    {
        uint32_t peer_flags;
        lock_acquire();
        peer_flags = g_s.peer_ready_flags;
        if (peer_flags & ISWS_READY_FLAG_VISIBILITY) {
            if (send_msg(ISWS_MSG_SUBSCRIBE_VISIBILITY, NULL, 0) != 0) {
                teardown();
                lock_release();
                return -1;
            }
            g_s.visibility_subscribed = 1;
        }
        g_s.session_gen = ++g_session_gen_counter;
        __atomic_store_n(&g_s.connected, 1, __ATOMIC_RELEASE);
        lock_release();
        notify_haptics_ready(peer_flags);
    }
    return 0;
}

int present_init(uint32_t width, uint32_t height) {
    return present_init_timeout(width, height, -1);
}

int present_send_keyboard_request(uint32_t show, uint32_t traits,
                                  float frame_h_pts) {
    isws_keyboard_req_t r;
    uint8_t pb[ISWS_KEYBOARD_PAYLOAD_SIZE];
    size_t n;
    int rc;
    r.show = show ? 1u : 0u;
    r.traits = traits;
    r.frame_h_pts = frame_h_pts;
    r.reserved = 0;
    n = isws_encode_keyboard_req(pb, sizeof(pb), &r);
    if (n != ISWS_KEYBOARD_PAYLOAD_SIZE) return -1;
    lock_acquire();
    if (!live()) {
        lock_release();
        return -1;
    }
    rc = send_msg(ISWS_MSG_KEYBOARD, pb, (uint32_t)n);
    if (rc != 0) mark_dead();
    lock_release();
    if (rc != 0) notify_haptics_disconnected();
    return rc;
}

int present_send_status_bar(uint32_t style, uint32_t flags) {
    isws_status_bar_t m;
    uint8_t pb[ISWS_STATUS_BAR_PAYLOAD_SIZE];
    int rc;
    m.style = style;
    m.flags = flags;
    if (isws_encode_status_bar(pb, sizeof(pb), &m) != ISWS_STATUS_BAR_PAYLOAD_SIZE) return -1;
    lock_acquire();
    if (!live()) {
        lock_release();
        return -1;
    }
    if ((g_s.peer_ready_flags & ISWS_READY_FLAG_STATUS_BAR) == 0u) {
        lock_release();
        return -2;
    }
    rc = send_msg(ISWS_MSG_STATUS_BAR, pb, (uint32_t)sizeof(pb));
    if (rc != 0) mark_dead();
    lock_release();
    if (rc != 0) notify_haptics_disconnected();
    return rc;
}

int present_peer_supports_haptics(void) {
    int r;
    lock_acquire();
    r = (live() && (g_s.peer_ready_flags & ISWS_READY_FLAG_HAPTICS) != 0u) ? 1 : 0;
    lock_release();
    return r;
}

uint32_t present_peer_haptic_caps(void) {
    uint32_t caps = 0u;
    lock_acquire();
    if (live() && (g_s.peer_ready_flags & ISWS_READY_FLAG_HAPTICS) != 0u) {
        caps = g_s.peer_ready_flags & ISWS_READY_HAPTIC_CAPS_MASK;
    }
    lock_release();
    return caps;
}

int present_send_haptic(const uint8_t *payload, size_t len) {
    isws_haptic_t check;
    int rc;
    if (!payload || len != ISWS_HAPTIC_PAYLOAD_SIZE) return -1;
    if (isws_decode_haptic(payload, len, &check) != 0) return -1;
    lock_acquire();
    if (!live()) {
        lock_release();
        return -1;
    }
    if ((g_s.peer_ready_flags & ISWS_READY_FLAG_HAPTICS) == 0u) {
        lock_release();
        return -2;
    }
    rc = send_msg(ISWS_MSG_HAPTIC, payload, (uint32_t)len);
    if (rc != 0) mark_dead();
    lock_release();
    if (rc != 0) notify_haptics_disconnected();
    return rc;
}

int present_peer_supports_docpicker(void) {
    int r;
    lock_acquire();
    r = (live() && (g_s.peer_ready_flags & ISWS_READY_FLAG_DOCPICKER) != 0u) ? 1 : 0;
    lock_release();
    return r;
}

uint64_t present_session_gen(void) {
    uint64_t gen;
    lock_acquire();
    gen = live() ? g_s.session_gen : 0u;
    lock_release();
    return gen;
}

int present_send_docpicker_req(const isws_docpicker_req_t *req) {
    uint8_t pb[ISWS_DOCPICKER_REQ_MAX_SIZE];
    size_t n;
    int rc;
    if (!req) return -1;
    n = isws_encode_docpicker_req(pb, sizeof(pb), req);
    if (n == 0) return -1;
    lock_acquire();
    if (!live()) {
        lock_release();
        return -1;
    }
    if ((g_s.peer_ready_flags & ISWS_READY_FLAG_DOCPICKER) == 0u) {
        lock_release();
        return -2;
    }
    rc = send_msg(ISWS_MSG_DOCPICKER_REQ, pb, (uint32_t)n);
    if (rc != 0) mark_dead();
    lock_release();
    if (rc != 0) notify_haptics_disconnected();
    return rc;
}

int present_poll_docpicker_reply(isws_docpicker_reply_t *out) {
    if (!out) return 0;
    lock_acquire();
    if (g_s.dp_len == 0) {
        lock_release();
        return 0;
    }
    *out = g_s.dp_queue[g_s.dp_head];
    g_s.dp_head = (g_s.dp_head + 1u) % PRESENT_DOCPICKER_QUEUE_LEN;
    g_s.dp_len--;
    lock_release();
    return 1;
}

int present_peer_supports_safari(void) {
    int r;
    lock_acquire();
    r = (live() && (g_s.peer_ready_flags & ISWS_READY_FLAG_SAFARI) != 0u) ? 1 : 0;
    lock_release();
    return r;
}

int present_send_safari_open(const isws_safari_open_t *req) {
    uint8_t pb[ISWS_SAFARI_OPEN_MAX_SIZE];
    size_t n;
    int rc;
    if (!req) return -1;
    n = isws_encode_safari_open(pb, sizeof(pb), req);
    if (n == 0) return -1;
    lock_acquire();
    if (!live()) {
        lock_release();
        return -1;
    }
    if ((g_s.peer_ready_flags & ISWS_READY_FLAG_SAFARI) == 0u) {
        lock_release();
        return -2;
    }
    rc = send_msg(ISWS_MSG_SAFARI_OPEN, pb, (uint32_t)n);
    if (rc != 0) mark_dead();
    lock_release();
    if (rc != 0) notify_haptics_disconnected();
    return rc;
}

int present_poll_safari_closed(isws_safari_closed_t *out) {
    if (!out) return 0;
    lock_acquire();
    if (g_s.safari_len == 0) {
        lock_release();
        return 0;
    }
    *out = g_s.safari_queue[g_s.safari_head];
    g_s.safari_head = (g_s.safari_head + 1u) % PRESENT_SAFARI_QUEUE_LEN;
    g_s.safari_len--;
    lock_release();
    return 1;
}

int present_peer_supports_auth(void) {
    int r;
    lock_acquire();
    r = (live() && (g_s.peer_ready_flags & ISWS_READY_FLAG_AUTH_TAB) != 0u) ? 1 : 0;
    lock_release();
    return r;
}

int present_send_auth_open(const isws_auth_open_t *req) {
    static uint8_t pb[ISWS_AUTH_OPEN_MAX_SIZE];
    size_t n;
    int rc;
    if (!req) return -1;
    lock_acquire();
    n = isws_encode_auth_open(pb, sizeof(pb), req);
    if (n == 0) {
        lock_release();
        return -1;
    }
    if (!live()) {
        lock_release();
        return -1;
    }
    if ((g_s.peer_ready_flags & ISWS_READY_FLAG_AUTH_TAB) == 0u) {
        lock_release();
        return -2;
    }
    rc = send_msg(ISWS_MSG_AUTH_OPEN, pb, (uint32_t)n);
    if (rc != 0) mark_dead();
    lock_release();
    if (rc != 0) notify_haptics_disconnected();
    return rc;
}

int present_poll_auth_done(isws_auth_done_t *out) {
    if (!out) return 0;
    lock_acquire();
    if (g_s.auth_len == 0) {
        lock_release();
        return 0;
    }
    *out = g_s.auth_queue[g_s.auth_head];
    g_s.auth_head = (g_s.auth_head + 1u) % PRESENT_AUTH_QUEUE_LEN;
    g_s.auth_len--;
    lock_release();
    return 1;
}

uint32_t present_peer_ready_flags(void) {
    uint32_t flags;
    lock_acquire();
    flags = live() ? g_s.peer_ready_flags : 0u;
    lock_release();
    return flags;
}

static int bridge_peer_supports(present_bridge_kind_t kind) {
    return (present_peer_ready_flags() & g_bridge_flags[kind]) != 0u ? 1 : 0;
}

int present_peer_supports_file_export(void) { return bridge_peer_supports(PRESENT_BRIDGE_FILE_EXPORT); }
int present_peer_supports_share(void) { return bridge_peer_supports(PRESENT_BRIDGE_SHARE); }
int present_peer_supports_photo_pick(void) { return bridge_peer_supports(PRESENT_BRIDGE_PHOTO_PICK); }
int present_peer_supports_media_save(void) { return bridge_peer_supports(PRESENT_BRIDGE_MEDIA_SAVE); }

static int bridge_send(present_bridge_kind_t kind, const uint8_t *body, size_t len) {
    uint16_t type = g_bridge_open_types[kind];
    int rc;
    if (!bridge_body_ok(type, body, len)) return -1;
    lock_acquire();
    if (!live()) {
        lock_release();
        return -1;
    }
    if ((g_s.peer_ready_flags & g_bridge_flags[kind]) == 0u) {
        lock_release();
        return -2;
    }
    rc = send_msg(type, body, (uint32_t)len);
    if (rc != 0) mark_dead();
    lock_release();
    if (rc != 0) notify_haptics_disconnected();
    return rc;
}

int present_send_file_export_open(const uint8_t *body, size_t len) {
    return bridge_send(PRESENT_BRIDGE_FILE_EXPORT, body, len);
}
int present_send_share_open(const uint8_t *body, size_t len) {
    return bridge_send(PRESENT_BRIDGE_SHARE, body, len);
}
int present_send_photo_pick_open(const uint8_t *body, size_t len) {
    return bridge_send(PRESENT_BRIDGE_PHOTO_PICK, body, len);
}
int present_send_media_save(const uint8_t *body, size_t len) {
    return bridge_send(PRESENT_BRIDGE_MEDIA_SAVE, body, len);
}

static int bridge_poll(present_bridge_kind_t kind, present_bridge_result_t *out) {
    present_bridge_queue_t *q = &g_s.bridge[kind];
    if (!out) return 0;
    lock_acquire();
    if (q->len == 0) {
        lock_release();
        return 0;
    }
    *out = q->slot[q->head];
    q->head = (q->head + 1u) % PRESENT_BRIDGE_QUEUE_LEN;
    q->len--;
    lock_release();
    return 1;
}

int present_poll_file_export_result(present_bridge_result_t *out) {
    return bridge_poll(PRESENT_BRIDGE_FILE_EXPORT, out);
}
int present_poll_share_result(present_bridge_result_t *out) {
    return bridge_poll(PRESENT_BRIDGE_SHARE, out);
}
int present_poll_photo_pick_result(present_bridge_result_t *out) {
    return bridge_poll(PRESENT_BRIDGE_PHOTO_PICK, out);
}
int present_poll_media_save_result(present_bridge_result_t *out) {
    return bridge_poll(PRESENT_BRIDGE_MEDIA_SAVE, out);
}

void present_shutdown(void) {
    lock_acquire();
    if (g_s.sock >= 0 && !g_s.dead) {
        /* Best effort GOODBYE; a dead peer makes this fail silently. */
        send_msg(ISWS_MSG_GOODBYE, NULL, 0);
    }
    teardown();
    lock_release();
    notify_haptics_disconnected();
}

int present_connected(void) {
    int r;
    lock_acquire();
    r = live() ? 1 : 0;
    lock_release();
    return r;
}

/* ------------------------------------------------------------------ */
/* Framebuffer and presenting                                           */
/* ------------------------------------------------------------------ */

uint8_t *present_framebuffer(int index) {
    uint8_t *p = NULL;
    lock_acquire();
    if (live() && index >= 0 && index < (int)ISWS_NUM_BUFFERS) {
        p = g_s.mem + (size_t)index * g_s.stride * g_s.height;
    }
    lock_release();
    return p;
}

uint32_t present_stride(void) {
    uint32_t r = 0;
    lock_acquire();
    if (live()) r = g_s.stride;
    lock_release();
    return r;
}

uint32_t present_height(void) {
    uint32_t r = 0;
    lock_acquire();
    if (live()) r = g_s.height;
    lock_release();
    return r;
}

int present_buffer_fd(int index) {
    int fd = -1;
    lock_acquire();
    if (live() && index >= 0 && index < (int)ISWS_NUM_BUFFERS) {
        fd = g_s.mfd;
    }
    lock_release();
    return fd;
}

int present_present(int index, const isws_rect_t *damage,
                    uint32_t damage_count) {
    isws_present_t p;
    uint8_t pb[16 + 16 * ISWS_MAX_DAMAGE];
    size_t pn;
    if (index < 0 || index >= (int)ISWS_NUM_BUFFERS) return -1;
    if (damage_count > ISWS_MAX_DAMAGE) return -1;
    if (damage_count > 0 && damage == NULL) return -1;
    lock_acquire();
    if (!live()) {
        lock_release();
        return -1;
    }
    memset(&p, 0, sizeof(p));
    p.frame_id = g_s.next_frame_id++;
    p.buffer_index = (uint32_t)index;
    p.damage_count = damage_count;
    if (damage_count > 0) {
        uint32_t i;
        for (i = 0; i < damage_count; i++) p.damage[i] = damage[i];
    }
    pn = isws_encode_present(pb, sizeof(pb), &p);
    if (pn == 0) {
        lock_release();
        return -1;
    }
    if (send_msg(ISWS_MSG_PRESENT, pb, (uint32_t)pn) != 0) {
        /* The peer is gone: mark the session dead and close the
         * socket. The memfd stays mapped until present_shutdown(). */
        mark_dead();
        lock_release();
        notify_haptics_disconnected();
        return -1;
    }
    lock_release();
    notify_haptics_tick();
    return 0;
}

/* ------------------------------------------------------------------ */
/* Vsync                                                                */
/* ------------------------------------------------------------------ */

int present_wait_vsync(int64_t *vsync_ns_out, int timeout_ms) {
    uint64_t gen;
    int64_t deadline = 0;
    int first = 1;
    if (vsync_ns_out == NULL) return -1;
    lock_acquire();
    if (!live()) {
        lock_release();
        return -1;
    }
    gen = g_s.vsync_gen;
    lock_release();
    if (timeout_ms >= 0)
        deadline = now_ns() + (int64_t)timeout_ms * 1000000LL;
    for (;;) {
        int64_t remain;
        int sock;
        pw_pollfd_t pfd;
        pw_timespec_t ts;
        pw_timespec_t *tsp = NULL;
        long pr;
        int rr;

        lock_acquire();
        if (!live()) {
            lock_release();
            return -1;
        }
        if (g_s.vsync_gen != gen) {
            *vsync_ns_out = g_s.last_vsync_ns;
            lock_release();
            return 0;
        }
        sock = g_s.sock;
        lock_release();

        if (timeout_ms < 0) {
            remain = 10000000LL; /* 10 ms slice so another reader waking vsync_gen is noticed */
        } else {
            remain = deadline - now_ns();
            if (remain <= 0) {
                if (first && timeout_ms == 0) {
                    remain = 0; /* poll once */
                } else {
                    return 1; /* timeout */
                }
            } else if (remain > 10000000LL) {
                remain = 10000000LL;
            }
        }
        first = 0;

        ts.tv_sec = remain / 1000000000LL;
        ts.tv_nsec = remain % 1000000000LL;
        tsp = &ts;
        pfd.fd = sock;
        pfd.events = POLLIN;
        pfd.revents = 0;
        pr = sys5(SYS_ppoll, &pfd, 1, tsp, 0, 0);
        if (pr == 0) {
            if (timeout_ms == 0) return 1;
            continue;
        }
        if (pr < 0) {
            if (pr == -LINUX_EINTR) continue;
            lock_acquire();
            if (live() && g_s.sock == sock) mark_dead();
            lock_release();
            return -1;
        }

        lock_acquire();
        if (!live() || g_s.sock != sock) {
            lock_release();
            return -1;
        }
        if (g_s.vsync_gen != gen) {
            *vsync_ns_out = g_s.last_vsync_ns;
            lock_release();
            return 0;
        }
        rr = rx_read_once();
        if (rr < 0) {
            mark_dead();
            lock_release();
            notify_haptics_disconnected();
            return -1;
        }
        if (g_s.vsync_gen != gen) {
            *vsync_ns_out = g_s.last_vsync_ns;
            lock_release();
            return 0;
        }
        lock_release();
    }
}

int64_t present_last_vsync_ns(void) {
    int64_t r;
    lock_acquire();
    r = g_s.last_vsync_ns;
    lock_release();
    return r;
}

uint64_t present_last_frame_id(void) {
    uint64_t r;
    lock_acquire();
    r = g_s.last_frame_id;
    lock_release();
    return r;
}

uint64_t present_next_frame_id(void) {
    uint64_t r;
    lock_acquire();
    r = g_s.next_frame_id;
    lock_release();
    return r;
}

/* ------------------------------------------------------------------ */
/* Event pump and queue                                                 */
/* ------------------------------------------------------------------ */

int present_pump(void) {
    int r;
    lock_acquire();
    if (!live()) {
        lock_release();
        return -1;
    }
    for (int iter = 0; iter < 16; iter++) {
        r = rx_poll(0);
        if (r < 0) {
            mark_dead();
            lock_release();
            notify_haptics_disconnected();
            return -1;
        }
        if (r == 1) break; /* no more data available */
    }
    lock_release();
    fakeboard_flush_visibility();
    notify_haptics_tick();
    return 0;
}

int present_wait_readable(int timeout_ms) {
    int sock, wake_r;
    uint32_t queued;
    pw_pollfd_t pfds[2];
    pw_timespec_t ts;
    pw_timespec_t *tsp = NULL;
    long r;

    lock_acquire();
    sock = live() ? g_s.sock : -1;
    wake_r = g_s.wake_r;
    queued = g_s.q_len;
    if (queued > 0 && wake_r >= 0) {
        uint8_t drain[32];
        while (sys3(SYS_read, wake_r, (long)drain, (long)sizeof(drain)) > 0) {}
    }
    lock_release();
    if (sock < 0) return -1;
    if (queued > 0) return 0;

    if (timeout_ms >= 0) {
        ts.tv_sec = (int64_t)timeout_ms / 1000LL;
        ts.tv_nsec = ((int64_t)timeout_ms % 1000LL) * 1000000LL;
        tsp = &ts;
    }
    pfds[0].fd = sock;
    pfds[0].events = POLLIN;
    pfds[0].revents = 0;
    pfds[1].fd = wake_r;
    pfds[1].events = POLLIN;
    pfds[1].revents = 0;
    r = sys5(SYS_ppoll, pfds, wake_r >= 0 ? 2 : 1, tsp, 0, 0);
    if (r > 0) {
        if (wake_r >= 0 && (pfds[1].revents & POLLIN)) {
            uint8_t drain[32];
            lock_acquire();
            if (g_s.wake_r == wake_r) {
                while (sys3(SYS_read, wake_r, (long)drain, (long)sizeof(drain)) > 0) {}
            }
            lock_release();
        }
        return (pfds[0].revents != 0) ? 1 : 0;
    }
    if (r == 0 || r == -LINUX_EINTR) return 0;
    return -1;
}

int present_poll_event(present_event_t *out) {
    present_event_t ev;
    if (out == NULL) return 0;
    fakeboard_flush_visibility();
    lock_acquire();
    if (g_s.q_len == 0) {
        lock_release();
        return 0;
    }
    ev = g_s.queue[g_s.q_head];
    g_s.q_head = (g_s.q_head + 1) % PRESENT_EVENT_QUEUE_LEN;
    g_s.q_len--;
    lock_release();
    *out = ev;
    return 1;
}

uint64_t present_dropped_events(void) {
    uint64_t r;
    lock_acquire();
    r = g_s.dropped;
    lock_release();
    return r;
}

/* TOUCH payloads dropped as invalid instead of killing the session
 * (F1). Additive; the counter is per process, not per session. */
uint64_t present_touch_invalid_dropped(void) {
    uint64_t r;
    lock_acquire();
    r = g_s.touch_invalid;
    lock_release();
    return r;
}

isws_info_t present_last_info(void) {
    isws_info_t info;
    lock_acquire();
    info = g_s.last_info;
    lock_release();
    return info;
}

uint64_t present_info_revision(void) {
    lock_acquire();
    uint64_t revision = g_info_revision;
    lock_release();
    return revision;
}

int present_get_visibility(isws_visibility_t *out) {
    if (!out) return 0;
    lock_acquire();
    *out = g_visibility;
    lock_release();
    return out->revision != 0;
}
