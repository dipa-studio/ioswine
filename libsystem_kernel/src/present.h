/*
 * present.h - lsk-side presenter client for the ioswine-surface protocol.
 *
 * Fixed API contract between the presenter client (present.c) and its
 * consumers: the renderer (framebuffer + PRESENT), the display/vsync
 * layer (CADisplayLink feed), and the HID event builder (hidevent.c,
 * which consumes isws_touch_t values from the event queue).
 *
 * This header is the contract. Do not change field names, types or
 * function signatures without updating every consumer.
 *
 * Freestanding: C11, no libc. Depends on protocol.h (isws_* types).
 * present.c uses linux.h (raw syscalls) for socket/memfd/mmap; this
 * header does not.
 */
#pragma once

#include <stdint.h>
#include <stddef.h>
#include "protocol.h"

/* ------------------------------------------------------------------ */
/* Event queue                                                          */
/* ------------------------------------------------------------------ */

typedef enum {
    PRESENT_EV_TOUCH = 1,
    PRESENT_EV_KEY,
    PRESENT_EV_FOCUS,
    PRESENT_EV_INFO,
    PRESENT_EV_TEXT
} present_ev_kind_t;

typedef struct {
    present_ev_kind_t kind;
    union {
        isws_touch_t touch;
        isws_key_t key;
        isws_focus_t focus;
        isws_info_t info;
        isws_text_t text;
    } u;
} present_event_t;

/* Queue depth. When the queue is full, present_pump() drops the oldest
 * pending event to make room and counts it (see present_dropped_events).
 * Touch moves are the common case; down/up/cancel/key/focus/info are
 * rare, so a drop normally only loses a move. */
#define PRESENT_EVENT_QUEUE_LEN 64

/* ------------------------------------------------------------------ */
/* Lifecycle                                                            */
/* ------------------------------------------------------------------ */

/* Connect to @ioswine-surface, create the memfd double buffer, send
 * HELLO + memfd (SCM_RIGHTS), wait for READY (up to 5 s). The client
 * frame is width x height pixels, BGRA8888 premultiplied, stride =
 * width * 4. Returns 0 on success, -1 on error (no connection, no
 * READY, server ERROR, bad geometry). On failure nothing is left
 * half-open: the socket is closed and the memfd unmapped. */
int present_init(uint32_t width, uint32_t height);

/* Same as present_init(), but bounds the READY wait to ready_timeout_ms
 * (< 0 uses the default 5000 ms). */
int present_init_timeout(uint32_t width, uint32_t height, int ready_timeout_ms);

/* Bytes per row of a presenter frame of `width` pixels: the single
 * source of truth for the presenter stride (tight, width * 4).
 * Returns 0 for width == 0, width > ISWS_MAX_WIDTH, or overflow.
 * The IOSurface side keeps its own aligned bytes_per_row (64-byte
 * aligned); the copy layers translate between the two row by row,
 * they never assume the strides are equal. */
uint32_t present_stride_for_width(uint32_t width);

/* Frame id the next PRESENT will carry (== PRESENTs sent this
 * session). 0 before any init. Lets a second consumer (the
 * snapshot / present_api layer, or cadisplay) compute the exact
 * in-flight count as next - (last_frame_id + 1) without keeping
 * its own counter, which would drift whenever another consumer
 * presents directly. */
uint64_t present_next_frame_id(void);

/* CLOCK_MONOTONIC ns, same clock as present_last_vsync_ns.
 * Returns 0 if the clock cannot be read. */
int64_t present_now_ns(void);

/* Exported convenience API: lazily initializes at w x h, copies/clips
 * BGRA8888 rows from bgra (with stride bytes/row), and presents. Returns
 * 0 on success, -1 if presenter socket is unavailable or on error.
 * Never crashes and never blocks > 100 ms. */
int ioswine_present_frame(const void *bgra, uint32_t w, uint32_t h,
                          uint32_t stride);

/* Same as ioswine_present_frame(), but submits `damage` rects with
 * the PRESENT (damage_count 0 means the whole frame; at most
 * ISWS_MAX_DAMAGE rects). Rects are clipped to the copied region
 * and empty rects are dropped; a caller passing a rect wholly
 * outside the frame gets damage_count 0 (whole frame) back on the
 * wire, never a bad rect. Geometry changes re-initialise the
 * session at the new size. */
int ioswine_present_frame_damage(const void *bgra, uint32_t w, uint32_t h,
                                 uint32_t stride,
                                 const isws_rect_t *damage,
                                 uint32_t damage_count);

/* Wait (up to timeout_ms, < 0 waits forever) until every PRESENT
 * sent so far has been acked by a FRAME_DONE. Returns 0 when
 * nothing is in flight, 1 on timeout, -1 on disconnect. */
int ioswine_present_flush(int timeout_ms);

/* Flush with a 100 ms budget, then send GOODBYE, close the socket,
 * unmap and close the memfd. Safe to call when not initialised.
 * After this, ioswine_present_frame() may be called again to
 * reconnect (fresh HELLO, fresh memfd). */
void ioswine_present_shutdown(void);

/* Send GOODBYE, close the socket, unmap and close the memfd. Safe to
 * call when not initialised. After this, present_init() may be called
 * again to reconnect (fresh HELLO, fresh memfd). */
void present_shutdown(void);

/* 1 if the client is connected and READY was received, 0 otherwise. */
int present_connected(void);

/* ------------------------------------------------------------------ */
/* Framebuffer and presenting                                           */
/* ------------------------------------------------------------------ */

/* Pointer to frame buffer `index` (0 or 1), or NULL if not
 * initialised / bad index. The renderer draws into this memory
 * directly (BGRA8888 premultiplied). */
uint8_t *present_framebuffer(int index);

/* Bytes per row of one buffer (== width * 4). 0 if not initialised. */
uint32_t present_stride(void);

/* Height in pixels of one buffer. 0 if not initialised. */
uint32_t present_height(void);

/* The memfd backing buffer `index` (0 or 1), for the cadisplay
 * zero-copy memfd-match check (task 012). present.c uses ONE memfd
 * for both buffers (buffer 1 at offset stride*height), so both
 * indices return the same fd; the match picks the lowest matching
 * index that is not in flight. Returns -1 if not initialised or
 * the index is bad. Additive only; no existing signature changes. */
int present_buffer_fd(int index);

/* Submit buffer `index` with damage rects (damage_count 0 means the
 * whole frame; at most ISWS_MAX_DAMAGE rects). The buffer must not
 * already be in flight (a previous PRESENT for it must have been
 * acked, or dropped by the server). Returns 0 on success, -1 on
 * error (not connected, bad index, send failure). The caller owns
 * pacing: wait for the FRAME_DONE of a buffer before reusing it
 * (present_wait_vsync), with a one-frame-period timeout after which
 * it may present on the other buffer anyway. */
int present_present(int index, const isws_rect_t *damage,
                    uint32_t damage_count);

/* ------------------------------------------------------------------ */
/* Vsync (FRAME_DONE)                                                   */
/* ------------------------------------------------------------------ */

/* Wait for the next FRAME_DONE (timeout_ms < 0 waits forever, 0 polls
 * once). Returns 0 and fills *vsync_ns_out with the vsync timestamp
 * (CLOCK_MONOTONIC ns, from the FRAME_DONE) on a new ack, 1 on
 * timeout, -1 on error or disconnect. This is the vsync source that
 * feeds CADisplayLink / the CA local display timing: one call per
 * display refresh, driven by the server's AChoreographer callback.
 * Note the FRAME_DONE vsync is the most recent vsync at ack time, not
 * a guarantee the frame hit that exact vsync. */
int present_wait_vsync(int64_t *vsync_ns_out, int timeout_ms);

/* CLOCK_MONOTONIC ns of the latest FRAME_DONE vsync, or -1 if no
 * FRAME_DONE has arrived yet. */
int64_t present_last_vsync_ns(void);

/* Frame id of the latest FRAME_DONE, or (uint64_t)-1 if none yet. */
uint64_t present_last_frame_id(void);

/* ------------------------------------------------------------------ */
/* Event pump and queue                                                 */
/* ------------------------------------------------------------------ */

/* Read available messages from the socket once (non-blocking) and
 * dispatch them: FRAME_DONE updates the vsync state, TOUCH / KEY /
 * FOCUS / INFO go into the event queue. Returns 0 on success, -1 on
 * disconnect, protocol error or ERROR from the server. Callers that
 * block in present_wait_vsync() do not need to call this separately;
 * callers that poll the queue should call present_pump() first. */
int present_pump(void);

/* Wait up to timeout_ms (< 0 waits forever, 0 polls once) for the
 * presenter socket to become readable, without consuming bytes.
 * Returns 1 if readable, 0 on timeout, -1 if not connected or error. */
int present_wait_readable(int timeout_ms);

/* Dequeue one pending event. Returns 1 if an event was written to
 * *out, 0 if the queue is empty. Does not touch the socket; call
 * present_pump() first to refill the queue. */
int present_poll_event(present_event_t *out);

/* Send a keyboard visibility request (ISWS_MSG_KEYBOARD) to the
 * presenter: show != 0 asks the presenter to show the soft
 * keyboard, show == 0 asks it to hide it. traits is the
 * KB_TRAIT_* bitfield, frame_h_pts the keyboard height in window
 * points (0 = unknown, v1). Returns 0 on success, -1 if not
 * connected or the send failed. Added by 019 lane 06. */
int present_send_keyboard_request(uint32_t show, uint32_t traits,
                                  float frame_h_pts);

/* Status bar appearance (ISWS_MSG_STATUS_BAR): style is
 * ISWS_STATUS_BAR_DARK_CONTENT or _LIGHT_CONTENT, flags
 * ISWS_STATUS_BAR_FLAG_*. Returns 0 on success, -2 if the connected peer
 * does not advertise ISWS_READY_FLAG_STATUS_BAR (session kept alive), or
 * -1 on an invalid report, disconnect or send error. */
int present_send_status_bar(uint32_t style, uint32_t flags);

/* Haptic transport and capability negotiation (076).
 * present_peer_supports_haptics() returns 1 when connected to a presenter
 * that advertised ISWS_READY_FLAG_HAPTICS in READY.flags, else 0 (older
 * peers send flags=0 and never receive ISWS_MSG_HAPTIC).
 * present_peer_haptic_caps() returns the negotiated effect bitmask
 * (ISWS_READY_HAPTIC_CAPS_MASK bits) when supported, else 0.
 * present_send_haptic() validates the 32-byte payload and sends it
 * atomically under the presenter lock so stream writes cannot interleave.
 * Returns 0 on success, -2 if the connected peer does not advertise
 * haptics (session kept alive), or -1 on invalid payload / disconnect /
 * send error. */
int present_peer_supports_haptics(void);
uint32_t present_peer_haptic_caps(void);
int present_send_haptic(const uint8_t *payload, size_t len);

/* Guest document picker transport (081).
 * present_peer_supports_docpicker() returns 1 when connected to a presenter
 * that advertised ISWS_READY_FLAG_DOCPICKER in READY.flags, else 0.
 * present_session_gen() returns a nonzero monotonic session generation while
 * connected, or 0 while disconnected (detects disconnect/reconnect mid-pick).
 * present_send_docpicker_req() validates and sends ISWS_MSG_DOCPICKER_REQ
 * atomically under the presenter lock. Returns 0 on success, -2 if the peer
 * does not advertise docpicker (session kept alive), or -1 on invalid request /
 * disconnect / send error.
 * present_poll_docpicker_reply() dequeues one ISWS_MSG_DOCPICKER_REPLY from a
 * dedicated non-lossy queue (never evicted by TOUCH floods). Returns 1 if a
 * reply was written to *out, 0 if empty. */
int present_peer_supports_docpicker(void);
uint64_t present_session_gen(void);
int present_send_docpicker_req(const isws_docpicker_req_t *req);
int present_poll_docpicker_reply(isws_docpicker_reply_t *out);

/* Guest Safari Custom Tabs URL bridge transport (081).
 * present_peer_supports_safari() returns 1 when connected to a presenter
 * that advertised ISWS_READY_FLAG_SAFARI in READY.flags, else 0.
 * present_send_safari_open() validates (http/https only, <= 2048 bytes) and
 * sends ISWS_MSG_SAFARI_OPEN atomically under the presenter lock. Returns 0
 * on success, -2 if the peer does not advertise safari (session kept alive),
 * or -1 on invalid request / disconnect / send error.
 * present_poll_safari_closed() dequeues one ISWS_MSG_SAFARI_CLOSED from a
 * dedicated non-lossy queue (never evicted by TOUCH floods). Returns 1 if a
 * message was written to *out, 0 if empty. */
int present_peer_supports_safari(void);
int present_send_safari_open(const isws_safari_open_t *req);
int present_poll_safari_closed(isws_safari_closed_t *out);

/* Guest Web Authentication (Android Auth Tab) bridge transport (083).
 * present_peer_supports_auth() returns 1 when connected to a presenter that
 * advertised ISWS_READY_FLAG_AUTH_TAB in READY.flags, else 0.
 * present_send_auth_open() validates and sends ISWS_MSG_AUTH_OPEN atomically
 * under the presenter lock. Returns 0 on success, -2 if the peer does not
 * advertise Auth Tab (session kept alive), or -1 on invalid request /
 * disconnect / send error.
 * present_poll_auth_done() dequeues one ISWS_MSG_AUTH_DONE from a dedicated
 * non-lossy queue (never evicted by TOUCH floods). Returns 1 if a message was
 * written to *out, 0 if empty. */
int present_peer_supports_auth(void);
int present_send_auth_open(const isws_auth_open_t *req);
int present_poll_auth_done(isws_auth_done_t *out);

/* File export / share and gallery pick / media save transport (082).
 * Bodies are the exact wire payloads of export_share_bridge.h
 * (esb_encode_* / esb_decode_*) and photos_bridge.h (photos_encode /
 * photos_decode); present.c checks only the envelope so it links without
 * either module.
 *
 * present_peer_ready_flags() returns READY.flags while connected, else 0.
 * present_peer_supports_*() return 1 when connected to a presenter that
 * advertised the matching ISWS_READY_FLAG_* (FILE_EXPORT, SHARE, PHOTO_PICK,
 * MEDIA_SAVE), else 0.
 *
 * present_send_*() check the payload length against
 * isws_bridge_payload_bounds() and a nonzero little-endian u64 request_id in
 * bytes 0..7, then send the message atomically under the presenter lock.
 * Returns 0 on success, -2 if the peer does not advertise the flag (session
 * kept alive, nothing sent), -1 on invalid body / disconnect / send error.
 *
 * Results (0x8c..0x8f) land in four dedicated mailboxes of
 * PRESENT_BRIDGE_QUEUE_LEN entries each, never in the lossy touch queue.
 * A full mailbox drops its oldest entry. A result for a capability the
 * presenter did not advertise is dropped; a bad length, nonzero header flags
 * or a zero request_id is a protocol error. Mailboxes are cleared on connect,
 * shutdown and failed init. present_poll_*() dequeue one entry: 1 when *out
 * was written, 0 when empty. out->session_gen is present_session_gen() at
 * arrival; consumers drop entries whose generation is no longer current. */
#define PRESENT_BRIDGE_QUEUE_LEN   4u
#define PRESENT_BRIDGE_RESULT_MAX  ISWS_PHOTO_PICK_RESULT_MAX_SIZE

typedef struct {
    uint64_t session_gen;
    uint32_t len;
    uint8_t  body[PRESENT_BRIDGE_RESULT_MAX];
} present_bridge_result_t;

uint32_t present_peer_ready_flags(void);
int present_peer_supports_file_export(void);
int present_peer_supports_share(void);
int present_peer_supports_photo_pick(void);
int present_peer_supports_media_save(void);
int present_send_file_export_open(const uint8_t *body, size_t len);
int present_send_share_open(const uint8_t *body, size_t len);
int present_send_photo_pick_open(const uint8_t *body, size_t len);
int present_send_media_save(const uint8_t *body, size_t len);
int present_poll_file_export_result(present_bridge_result_t *out);
int present_poll_share_result(present_bridge_result_t *out);
int present_poll_photo_pick_result(present_bridge_result_t *out);
int present_poll_media_save_result(present_bridge_result_t *out);

/* Number of events dropped because the queue was full (see above). */
uint64_t present_dropped_events(void);

/* TOUCH payloads dropped as invalid instead of killing the session.
 * A nonzero count means the presenter sent a malformed TOUCH (bad
 * action, pointer id, or pointer count); the session stays alive. */
uint64_t present_touch_invalid_dropped(void);

/* Latest INFO mapping (screen/client sizes, scale, offsets, rotation),
 * or 0-filled if no INFO has arrived yet. The server already maps
 * touches into client pixels, so this is for the client's own layout. */
isws_info_t present_last_info(void);
/* A newly published target can have exactly the previous target's geometry. */
uint64_t present_info_revision(void);

/* Latest received Activity START/STOP, independent of focus and the event
 * queue. Returns 1 and copies the retained snapshot, or 0 (zero snapshot
 * before the first observation, or NULL output). This does not pump the
 * socket. A disconnect leaves the last observation available for comparison
 * with the next presenter's replay; it is not an observation of STOP. */
int present_get_visibility(isws_visibility_t *out);
