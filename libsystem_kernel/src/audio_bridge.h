/*
 * audio_bridge.h - Freestanding iOS guest <-> Android AAudio PCM bridge.
 *
 * Wire protocol (ISWA v1):
 *   - Transport: AF_UNIX SOCK_SEQPACKET (preferred) or SOCK_STREAM, bound to a
 *     filesystem path (default "/data/local/tmp/ioswine/audio.sock") or Linux
 *     abstract namespace ("@ioswine-audio").
 *   - Byte order: little-endian everywhere, serialized field-by-field so host
 *     struct alignment/padding never leaks onto the wire.
 *   - Framing: every message starts with a 20-byte header followed by
 *     `payload_bytes` (0..AUDIO_MAX_PAYLOAD_BYTES):
 *       offset  size  field
 *       0       4     magic         = 0x41575349 ("ISWA")
 *       4       2     version       = 1
 *       6       2     type          = AUDIO_MSG_*
 *       8       4     flags         = AUDIO_FLAG_*
 *       12      4     seq           = client request sequence (>= 1; 0 for events)
 *       16      4     payload_bytes = payload byte length
 *
 * Freestanding C11: no libc, no malloc, no bionic. Caller owns audio_bridge_t.
 */
#ifndef IOSWINE_AUDIO_BRIDGE_H
#define IOSWINE_AUDIO_BRIDGE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------ */
/* Wire constants & bounds                                            */
/* ------------------------------------------------------------------ */

#define AUDIO_WIRE_MAGIC             0x41575349u /* "ISWA" LE */
#define AUDIO_WIRE_VERSION           1u

#define AUDIO_WIRE_HDR_SIZE          20u
#define AUDIO_WIRE_OPEN_SIZE         28u
#define AUDIO_WIRE_READY_SIZE        40u
#define AUDIO_WIRE_PCM_HDR_SIZE      16u
#define AUDIO_WIRE_ACK_SIZE          36u
#define AUDIO_WIRE_EVENT_SIZE        24u
#define AUDIO_WIRE_ERROR_MIN_SIZE    8u
#define AUDIO_WIRE_ERROR_MAX_TEXT    120u

/* 32 KiB max payload fits comfortably in a single AF_UNIX SOCK_SEQPACKET
 * datagram (including restricted socket buffers). Callers may pass larger
 * PCM buffers to audio_bridge_write_pcm(); the bridge chunks them aligned
 * to whole frames automatically. */
#define AUDIO_MAX_PAYLOAD_BYTES      32768u
#define AUDIO_MAX_PCM_BYTES          (AUDIO_MAX_PAYLOAD_BYTES - AUDIO_WIRE_PCM_HDR_SIZE)

#define AUDIO_MIN_SAMPLE_RATE        8000u
#define AUDIO_MAX_SAMPLE_RATE        192000u
#define AUDIO_MIN_CHANNELS           1u
#define AUDIO_MAX_CHANNELS           8u

#define AUDIO_BRIDGE_DEFAULT_SOCKET  "/data/local/tmp/ioswine/audio.sock"
#define AUDIO_BRIDGE_DEFAULT_CONNECT_TIMEOUT_MS 200
#define AUDIO_BRIDGE_DEFAULT_IO_TIMEOUT_MS      1000
#define AUDIO_BRIDGE_EVENT_QUEUE_LEN            16u

/* ------------------------------------------------------------------ */
/* Message types                                                      */
/* ------------------------------------------------------------------ */

/* Client -> helper */
#define AUDIO_MSG_OPEN               1u
#define AUDIO_MSG_PCM                2u
#define AUDIO_MSG_DRAIN              3u
#define AUDIO_MSG_FLUSH              4u
#define AUDIO_MSG_PAUSE              5u
#define AUDIO_MSG_RESUME             6u
#define AUDIO_MSG_STATUS             7u
#define AUDIO_MSG_CLOSE              8u

/* Helper -> client */
#define AUDIO_MSG_READY              0x81u
#define AUDIO_MSG_ACK                0x82u
#define AUDIO_MSG_EVENT              0x83u
#define AUDIO_MSG_ERROR              0x84u

/* Header flags */
#define AUDIO_FLAG_NONE              0u
#define AUDIO_FLAG_WANT_ACK          (1u << 0) /* valid on AUDIO_MSG_PCM */

/* ------------------------------------------------------------------ */
/* Audio format, usage, content & state enums                         */
/* ------------------------------------------------------------------ */

/* Interleaved linear PCM formats */
#define AUDIO_FMT_PCM_S16LE          1u /* signed 16-bit LE -> AAUDIO_FORMAT_PCM_I16 */
#define AUDIO_FMT_PCM_F32LE          2u /* IEEE-754 float32 -> AAUDIO_FORMAT_PCM_FLOAT */

/* Stream usage (maps to aaudio_usage_t) */
#define AUDIO_USAGE_MEDIA            0u
#define AUDIO_USAGE_GAME             1u
#define AUDIO_USAGE_VOICE            2u
#define AUDIO_USAGE_SONIFICATION     3u

/* Stream content type (maps to aaudio_content_type_t) */
#define AUDIO_CONTENT_MUSIC          0u
#define AUDIO_CONTENT_MOVIE          1u
#define AUDIO_CONTENT_SPEECH         2u
#define AUDIO_CONTENT_SONIFICATION   3u

/* OPEN request flags */
#define AUDIO_OPEN_FLAG_LOW_LATENCY  (1u << 0)
#define AUDIO_OPEN_FLAG_EXCLUSIVE    (1u << 1)
#define AUDIO_OPEN_FLAG_VALID_MASK   (AUDIO_OPEN_FLAG_LOW_LATENCY | AUDIO_OPEN_FLAG_EXCLUSIVE)

/* PCM chunk flags */
#define AUDIO_PCM_FLAG_DISCONTINUITY (1u << 0)
#define AUDIO_PCM_FLAG_SILENCE       (1u << 1)
#define AUDIO_PCM_FLAG_VALID_MASK    (AUDIO_PCM_FLAG_DISCONTINUITY | AUDIO_PCM_FLAG_SILENCE)

/* Sharing / performance mode reported in READY */
#define AUDIO_SHARING_SHARED         0u
#define AUDIO_SHARING_EXCLUSIVE      1u

#define AUDIO_PERF_NONE              0u
#define AUDIO_PERF_POWER_SAVING      1u
#define AUDIO_PERF_LOW_LATENCY       2u

/* Stream lifecycle states */
#define AUDIO_STATE_CLOSED           0u
#define AUDIO_STATE_OPEN             1u
#define AUDIO_STATE_STARTED          2u
#define AUDIO_STATE_PAUSED           3u
#define AUDIO_STATE_FLUSHED          4u
#define AUDIO_STATE_DISCONNECTED     5u
#define AUDIO_STATE_INTERRUPTED      6u

/* Audio focus states */
#define AUDIO_FOCUS_GAIN             0u
#define AUDIO_FOCUS_LOSS             1u
#define AUDIO_FOCUS_LOSS_TRANSIENT   2u
#define AUDIO_FOCUS_DUCK             3u

/* Unsolicited helper -> client events */
#define AUDIO_EV_UNDERRUN            1u
#define AUDIO_EV_ROUTE_CHANGED       2u
#define AUDIO_EV_DISCONNECTED        3u
#define AUDIO_EV_FOCUS_LOST          4u
#define AUDIO_EV_FOCUS_GAINED        5u
#define AUDIO_EV_FOCUS_DUCK          6u

/* Wire error codes (AUDIO_MSG_ERROR) */
#define AUDIO_ERR_NONE               0u
#define AUDIO_ERR_BAD_MAGIC          1u
#define AUDIO_ERR_BAD_VERSION        2u
#define AUDIO_ERR_BAD_HEADER         3u
#define AUDIO_ERR_BAD_FORMAT         4u
#define AUDIO_ERR_NOT_OPEN           5u
#define AUDIO_ERR_ALREADY_OPEN       6u
#define AUDIO_ERR_TRUNCATED          7u
#define AUDIO_ERR_AAUDIO_OPEN        8u
#define AUDIO_ERR_AAUDIO_WRITE       9u
#define AUDIO_ERR_DISCONNECTED       10u
#define AUDIO_ERR_FOCUS_LOST         11u
#define AUDIO_ERR_TIMEOUT            12u
#define AUDIO_ERR_INTERNAL           13u

/* Client transport selection */
#define AUDIO_TRANSPORT_AUTO         0 /* try SOCK_SEQPACKET, fallback SOCK_STREAM on EPROTOTYPE */
#define AUDIO_TRANSPORT_SEQPACKET    1
#define AUDIO_TRANSPORT_STREAM       2

/* Client API return codes */
#define AUDIO_BRIDGE_OK              0
#define AUDIO_BRIDGE_EINVAL         -1
#define AUDIO_BRIDGE_ENOHELPER      -2
#define AUDIO_BRIDGE_ETIMEDOUT      -3
#define AUDIO_BRIDGE_EAGAIN         -4
#define AUDIO_BRIDGE_EDISCONN       -5
#define AUDIO_BRIDGE_EPROTO         -6
#define AUDIO_BRIDGE_EHELPER        -7
#define AUDIO_BRIDGE_EFOCUS         -8
#define AUDIO_BRIDGE_ESTATE         -9

/* ------------------------------------------------------------------ */
/* Host-side message structs (serialized explicitly by wire codec)    */
/* ------------------------------------------------------------------ */

typedef struct {
    uint16_t version;
    uint16_t type;
    uint32_t flags;
    uint32_t seq;
    uint32_t payload_bytes;
} audio_wire_hdr_t;

typedef struct {
    uint32_t sample_rate;
    uint32_t channels;
    uint32_t format;
    uint32_t buffer_frames; /* 0 = helper picks default */
    uint32_t usage;
    uint32_t content_type;
    uint32_t open_flags;
} audio_open_params_t;

typedef struct {
    uint32_t status;
    uint32_t sample_rate;
    uint32_t channels;
    uint32_t format;
    uint32_t frames_per_burst;
    uint32_t buffer_size_frames;
    uint32_t buffer_capacity_frames;
    int32_t  device_id;
    uint32_t sharing_mode;
    uint32_t perf_mode;
} audio_ready_info_t;

typedef struct {
    uint32_t frames;
    uint32_t pcm_flags;
    uint64_t pts_frames;
} audio_pcm_hdr_t;

typedef struct {
    uint32_t status;
    uint32_t stream_state;
    uint32_t xrun_count;
    uint32_t focus_state;
    int32_t  device_id;
    uint64_t frames_written;
    uint64_t frames_read;
} audio_ack_info_t;

typedef struct {
    uint32_t event_kind;
    uint32_t xrun_count;
    int32_t  device_id;
    uint32_t focus_state;
    uint64_t frames_read;
} audio_event_info_t;

typedef struct {
    uint32_t error_code;
    int32_t  detail;
    char     text[AUDIO_WIRE_ERROR_MAX_TEXT + 1u];
} audio_error_info_t;

/* ------------------------------------------------------------------ */
/* Client context (caller-owned, no heap allocation)                  */
/* ------------------------------------------------------------------ */

typedef struct {
    int                fd;
    int                transport;       /* AUDIO_TRANSPORT_SEQPACKET or _STREAM */
    int                connected;       /* 1 while transport socket is live */
    int                opened;          /* 1 after READY, 0 before OPEN or after error */
    int                io_timeout_ms;   /* default AUDIO_BRIDGE_DEFAULT_IO_TIMEOUT_MS */
    uint32_t           next_seq;        /* next client sequence number (>= 1) */

    /* Negotiated stream configuration */
    uint32_t           sample_rate;
    uint32_t           channels;
    uint32_t           format;
    uint32_t           frame_bytes;
    uint32_t           frames_per_burst;
    uint32_t           buffer_size_frames;
    uint32_t           buffer_capacity_frames;
    uint32_t           sharing_mode;
    uint32_t           perf_mode;

    /* Live telemetry updated from READY / ACK / EVENT */
    uint32_t           stream_state;
    uint32_t           focus_state;
    int32_t            device_id;
    uint32_t           xrun_count;
    uint64_t           frames_submitted;
    uint64_t           frames_written_hw;
    uint64_t           frames_read_hw;

    /* Last wire error reported by helper */
    uint32_t           last_wire_error;
    int32_t            last_wire_detail;
    char               last_error_text[AUDIO_WIRE_ERROR_MAX_TEXT + 1u];

    /* Async event ring */
    audio_event_info_t events[AUDIO_BRIDGE_EVENT_QUEUE_LEN];
    uint32_t           ev_head;
    uint32_t           ev_len;
    uint64_t           events_dropped;
} audio_bridge_t;

/* ------------------------------------------------------------------ */
/* Format & validation helpers                                        */
/* ------------------------------------------------------------------ */

uint32_t audio_bridge_bytes_per_sample(uint32_t format);
uint32_t audio_bridge_frame_bytes(uint32_t format, uint32_t channels);
uint32_t audio_bridge_validate_open(const audio_open_params_t *p);
int      audio_bridge_valid_msg_type(uint16_t type);

/* ------------------------------------------------------------------ */
/* Wire codec (shared between guest client, helper server, host tests)*/
/* ------------------------------------------------------------------ */

size_t audio_wire_encode_hdr(uint8_t *out, uint16_t type, uint32_t flags,
                             uint32_t seq, uint32_t payload_bytes);
/* Returns AUDIO_ERR_NONE on success, or AUDIO_ERR_BAD_MAGIC /
 * AUDIO_ERR_BAD_VERSION / AUDIO_ERR_BAD_HEADER / AUDIO_ERR_TRUNCATED. */
uint32_t audio_wire_decode_hdr(const uint8_t *buf, size_t len,
                               audio_wire_hdr_t *out);

size_t   audio_wire_encode_open(uint8_t *out, const audio_open_params_t *p);
uint32_t audio_wire_decode_open(const uint8_t *buf, size_t len,
                                audio_open_params_t *out);

size_t   audio_wire_encode_ready(uint8_t *out, const audio_ready_info_t *r);
uint32_t audio_wire_decode_ready(const uint8_t *buf, size_t len,
                                 audio_ready_info_t *out);

size_t   audio_wire_encode_pcm_hdr(uint8_t *out, const audio_pcm_hdr_t *p);
uint32_t audio_wire_decode_pcm_hdr(const uint8_t *buf, size_t len,
                                   uint32_t frame_bytes, audio_pcm_hdr_t *out);

size_t   audio_wire_encode_ack(uint8_t *out, const audio_ack_info_t *a);
uint32_t audio_wire_decode_ack(const uint8_t *buf, size_t len,
                               audio_ack_info_t *out);

size_t   audio_wire_encode_event(uint8_t *out, const audio_event_info_t *ev);
uint32_t audio_wire_decode_event(const uint8_t *buf, size_t len,
                                 audio_event_info_t *out);

size_t   audio_wire_encode_error(uint8_t *out, size_t cap,
                                 uint32_t error_code, int32_t detail,
                                 const char *text);
uint32_t audio_wire_decode_error(const uint8_t *buf, size_t len,
                                 audio_error_info_t *out);

/* ------------------------------------------------------------------ */
/* Guest client lifecycle & PCM streaming                             */
/* ------------------------------------------------------------------ */

void audio_bridge_init(audio_bridge_t *ctx);

/* Connect to helper socket (`socket_path == NULL` uses
 * AUDIO_BRIDGE_DEFAULT_SOCKET; leading '@' uses Linux abstract socket).
 * Never hangs when helper is absent: fails fast with AUDIO_BRIDGE_ENOHELPER
 * or AUDIO_BRIDGE_ETIMEDOUT. */
int  audio_bridge_connect(audio_bridge_t *ctx, const char *socket_path,
                          int transport, int connect_timeout_ms);

/* Attach an already-connected socket fd (takes ownership on success).
 * `transport` must be AUDIO_TRANSPORT_SEQPACKET or AUDIO_TRANSPORT_STREAM. */
int  audio_bridge_attach_fd(audio_bridge_t *ctx, int fd, int transport);

void audio_bridge_set_io_timeout(audio_bridge_t *ctx, int io_timeout_ms);

/* Negotiate PCM stream parameters and wait for AUDIO_MSG_READY. */
int  audio_bridge_open(audio_bridge_t *ctx, const audio_open_params_t *params,
                       audio_ready_info_t *ready_out);

/* Stream `frames` interleaved PCM frames to the helper.
 * Automatically splits large buffers into frame-aligned chunks <=
 * AUDIO_MAX_PCM_BYTES.
 * - `want_ack`: if non-zero, requests and waits for AUDIO_MSG_ACK per chunk.
 * - `timeout_ms`: < 0 uses ctx->io_timeout_ms; 0 is non-blocking (returns
 *   AUDIO_BRIDGE_EAGAIN on backpressure); > 0 bounds wait per chunk.
 * - `frames_sent_out`: optional; always set to exact frames submitted before
 *   returning (even on partial progress / EAGAIN / ETIMEDOUT / error). */
int  audio_bridge_write_pcm(audio_bridge_t *ctx, const void *pcm,
                            uint32_t frames, uint32_t pcm_flags,
                            uint32_t want_ack, int timeout_ms,
                            uint32_t *frames_sent_out);

int  audio_bridge_drain(audio_bridge_t *ctx, int timeout_ms);
int  audio_bridge_flush(audio_bridge_t *ctx);
int  audio_bridge_pause(audio_bridge_t *ctx);
int  audio_bridge_resume(audio_bridge_t *ctx);
int  audio_bridge_status(audio_bridge_t *ctx, audio_ack_info_t *ack_out);

/* Drain any pending unsolicited events from the helper without blocking
 * longer than `timeout_ms` (0 polls non-blockingly). */
int  audio_bridge_poll_events(audio_bridge_t *ctx, int timeout_ms);

/* Pop oldest queued async event into *ev_out. Returns 1 if popped, 0 if empty. */
int  audio_bridge_pop_event(audio_bridge_t *ctx, audio_event_info_t *ev_out);

/* Cleanly close stream (best-effort AUDIO_MSG_CLOSE) and fd. Safe/idempotent. */
void audio_bridge_close(audio_bridge_t *ctx);

int  audio_bridge_is_connected(const audio_bridge_t *ctx);

#ifdef __cplusplus
}
#endif

#endif /* IOSWINE_AUDIO_BRIDGE_H */
