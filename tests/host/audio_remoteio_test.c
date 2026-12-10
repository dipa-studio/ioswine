/*
 * audio_remoteio_test.c - Host integration & ASan/UBSan test for
 * libsystem_kernel/src/audio_remoteio.{h,c}.
 *
 * Links the REAL audio_remoteio.c, audio_bridge.c, ipc.c, launchd.c,
 * xpcwire.c, and vm.c under tests/host/host-shim/linux.h and exercises
 * the exact 23G90 libEmbeddedSystemAUs.dylib AURemoteIO Mach MIG protocol
 * end-to-end against a real AF_UNIX ISWA v1 loopback PCM sink server.
 */
#define _POSIX_C_SOURCE 200809L

#include <dirent.h>
#include <errno.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "audio_bridge.h"
#include "audio_remoteio.h"
#include "ipc.h"
#include "launchd.h"
#include "svchost.h"
#include "xpcwire.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* ------------------------------------------------------------------ */
/* vm.c entry points & minimal host stubs for ipc.c / launchd.c       */
/* ------------------------------------------------------------------ */

extern int vm_map(uint32_t target, uintptr_t *address, size_t size,
                  uintptr_t mask, int flags, uint32_t object, uint64_t offset,
                  int copy, int cur_prot, int max_prot, int inherit)
    __asm__("_vm_map");
extern int mach_vm_allocate(uint32_t target, uint64_t *address, uint64_t size,
                            int flags) __asm__("_mach_vm_allocate");
extern int mach_vm_deallocate(uint32_t target, uint64_t address, uint64_t size)
    __asm__("_mach_vm_deallocate");

static const char *g_env_audio_sock = NULL;
static const char *g_env_audio_remoteio = NULL;
static const char *g_env_audio_latency_ms = NULL;
static uint32_t g_tb_numer = 1u;
static uint32_t g_tb_denom = 1u;

const char *lsk_getenv(const char *name) {
    if (!name) return NULL;
    if (strcmp(name, "IOSWINE_AUDIO_SOCK") == 0) return g_env_audio_sock;
    if (strcmp(name, "IOSWINE_AUDIO_REMOTEIO") == 0) return g_env_audio_remoteio;
    if (strcmp(name, "IOSWINE_AUDIO_LATENCY_MS") == 0) return g_env_audio_latency_ms;
    return NULL;
}

uint64_t _mach_absolute_time(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t ns = (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
    uint32_t numer = __atomic_load_n(&g_tb_numer, __ATOMIC_ACQUIRE);
    uint32_t denom = __atomic_load_n(&g_tb_denom, __ATOMIC_ACQUIRE);
    if (numer == 0u || denom == 0u || numer == denom) return ns;
    return (ns / numer) * denom + ((ns % numer) * denom) / numer;
}

int _mach_timebase_info(void *info) {
    uint32_t *p = (uint32_t *)info;
    p[0] = __atomic_load_n(&g_tb_numer, __ATOMIC_ACQUIRE);
    p[1] = __atomic_load_n(&g_tb_denom, __ATOMIC_ACQUIRE);
    return 0;
}

uint32_t _mach_thread_self(void) { return 0x303u; }
void snapshot_init(void) {}
void carender_init(void) {}
void set_errno(int err) { (void)err; }
int linux_to_darwin_errno(long linux_err) { return linux_err < 0 ? (int)(-linux_err) : 0; }
int cas_display_enabled(void) { return 0; }
int cas_display_register_locked(mach_port_name_t p) { (void)p; return 0; }
int hidsys_is_enabled(void) { return 0; }
void fakeboard_note_w00t(uint32_t s, uint32_t e) { (void)s; (void)e; }
int fakeboard_next_callout(uint8_t *b, uint32_t c, uint32_t *n, uint32_t *id) {
    (void)b; (void)c; (void)n; (void)id; return 0;
}
#define UNUSED_SVC(fn) \
    int fn(const mach_msg_header_t *h, uint32_t n, uint8_t *b, uint32_t c, uint32_t *l) { \
        (void)h; (void)n; (void)b; (void)c; (void)l; return 0; \
    }
UNUSED_SVC(bks_display_process_msg)
UNUSED_SVC(cas_display_process_msg)
UNUSED_SVC(svchost_process_msg)
UNUSED_SVC(iokit_process_msg)
UNUSED_SVC(hidsys_process_msg)
UNUSED_SVC(notifyd_process_msg)

/* ------------------------------------------------------------------ */
/* Test harness                                                       */
/* ------------------------------------------------------------------ */

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        g_failures++; \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

#define CHECK_EQ_I(a, b) do { \
    long long _a = (long long)(a); \
    long long _b = (long long)(b); \
    g_checks++; \
    if (_a != _b) { \
        g_failures++; \
        fprintf(stderr, "FAIL %s:%d: %s == %lld, want %lld\n", \
                __FILE__, __LINE__, #a, _a, _b); \
    } \
} while (0)

#define CHECK_EQ_U(a, b) do { \
    unsigned long long _a = (unsigned long long)(a); \
    unsigned long long _b = (unsigned long long)(b); \
    g_checks++; \
    if (_a != _b) { \
        g_failures++; \
        fprintf(stderr, "FAIL %s:%d: %s == %llu, want %llu\n", \
                __FILE__, __LINE__, #a, _a, _b); \
    } \
} while (0)

static int count_open_fds(void) {
    DIR *d = opendir("/proc/self/fd");
    if (!d) return -1;
    int n = 0;
    while (readdir(d) != NULL) n++;
    closedir(d);
    return n;
}

static unsigned count_threads(void) {
    DIR *d = opendir("/proc/self/task");
    if (!d) return 0u;
    unsigned n = 0u;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] != '.') n++;
    }
    closedir(d);
    return n;
}

static void sleep_ms(int ms) {
    struct timespec ts = { .tv_sec = ms / 1000, .tv_nsec = (long)(ms % 1000) * 1000000L };
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {}
}

/* ------------------------------------------------------------------ */
/* ISWA v1 host loopback PCM sink server                              */
/* ------------------------------------------------------------------ */

#define SINK_MAX_PCM_BYTES (65536u * 8u)
#define SINK_MAX_SESSIONS  4u

typedef struct {
    uint32_t sample_rate;
    uint32_t channels;
    uint32_t format;
    uint32_t frame_bytes;
    uint32_t frames_received;
    uint32_t silence_frames;
    uint32_t saw_drain;
    uint32_t saw_close;
    uint32_t xruns;
    uint32_t pcm_bytes;
    uint8_t  pcm[SINK_MAX_PCM_BYTES];
} sink_session_t;

typedef struct {
    char           sock_path[108];
    int            is_stream;
    uint32_t       burst_frames;
    uint32_t       buffer_size_frames; /* 0 -> burst * 4 */
    uint32_t       hw_lag_frames;      /* atomic: simulated AAudio FIFO backlog */
    uint32_t       max_sessions;
    uint32_t       inject_route_disconnect_at;
    int            listen_fd;
    pthread_t      tid;
    volatile int   ready;
    volatile int   stop;
    uint32_t       sessions_done;
    sink_session_t sessions[SINK_MAX_SESSIONS];
} sink_server_t;

static int sink_send_raw(int fd, int is_stream, const uint8_t *buf, size_t len) {
    size_t sent = 0u;
    while (sent < len) {
        ssize_t n = send(fd, buf + sent, len - sent, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        sent += (size_t)n;
        if (!is_stream && sent != len) return -1;
    }
    return 0;
}

static int sink_send_msg(int fd, int is_stream, uint16_t type, uint32_t seq,
                         const uint8_t *payload, uint32_t len) {
    uint8_t frame[AUDIO_WIRE_HDR_SIZE + 256u];
    audio_wire_encode_hdr(frame, type, AUDIO_FLAG_NONE, seq, len);
    if (len > 0u) memcpy(frame + AUDIO_WIRE_HDR_SIZE, payload, len);
    return sink_send_raw(fd, is_stream, frame, AUDIO_WIRE_HDR_SIZE + len);
}

static int sink_recv_exact(int fd, uint8_t *buf, size_t want) {
    size_t got = 0u;
    while (got < want) {
        ssize_t n = recv(fd, buf + got, want - got, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return (got == 0u) ? 0 : -1;
        got += (size_t)n;
    }
    return 1;
}

static int sink_recv_msg(int fd, int is_stream, audio_wire_hdr_t *hdr,
                         uint8_t *rx, size_t cap, const uint8_t **payload_out) {
    if (!is_stream) {
        ssize_t n = recv(fd, rx, cap, 0);
        if (n <= 0) return 0;
        if (audio_wire_decode_hdr(rx, (size_t)n, hdr) != AUDIO_ERR_NONE) return -1;
        if ((size_t)n != AUDIO_WIRE_HDR_SIZE + hdr->payload_bytes) return -1;
        *payload_out = rx + AUDIO_WIRE_HDR_SIZE;
        return 1;
    }
    int r = sink_recv_exact(fd, rx, AUDIO_WIRE_HDR_SIZE);
    if (r <= 0) return r;
    if (audio_wire_decode_hdr(rx, AUDIO_WIRE_HDR_SIZE, hdr) != AUDIO_ERR_NONE) return -1;
    if (hdr->payload_bytes > cap - AUDIO_WIRE_HDR_SIZE) return -1;
    if (hdr->payload_bytes > 0u) {
        r = sink_recv_exact(fd, rx + AUDIO_WIRE_HDR_SIZE, hdr->payload_bytes);
        if (r <= 0) return -1;
    }
    *payload_out = rx + AUDIO_WIRE_HDR_SIZE;
    return 1;
}

static void *sink_thread(void *arg) {
    sink_server_t *srv = (sink_server_t *)arg;
    static uint8_t rx[AUDIO_WIRE_HDR_SIZE + AUDIO_MAX_PAYLOAD_BYTES];
    srv->ready = 1;

    while (!srv->stop && srv->sessions_done < srv->max_sessions) {
        struct pollfd pfd = { .fd = srv->listen_fd, .events = POLLIN, .revents = 0 };
        int pr = poll(&pfd, 1, 50);
        if (pr <= 0) continue;

        int cfd = accept(srv->listen_fd, NULL, NULL);
        if (cfd < 0) continue;

        sink_session_t *s = &srv->sessions[srv->sessions_done];
        memset(s, 0, sizeof(*s));
        int route_injected = 0;
        int route_chunks_after = 0;

        for (;;) {
            audio_wire_hdr_t hdr;
            const uint8_t *payload = NULL;
            int r = sink_recv_msg(cfd, srv->is_stream, &hdr, rx, sizeof(rx), &payload);
            if (r <= 0) break;

            if (hdr.type == AUDIO_MSG_OPEN) {
                audio_open_params_t op;
                if (audio_wire_decode_open(payload, hdr.payload_bytes, &op) != AUDIO_ERR_NONE) {
                    break;
                }
                s->sample_rate = op.sample_rate;
                s->channels = op.channels;
                s->format = op.format;
                s->frame_bytes = audio_bridge_frame_bytes(op.format, op.channels);

                uint32_t bsz = srv->buffer_size_frames ? srv->buffer_size_frames
                                                       : (srv->burst_frames * 4u);
                uint32_t bcap = bsz * 2u;
                if (bcap < srv->burst_frames * 8u) bcap = srv->burst_frames * 8u;
                audio_ready_info_t ready = {
                    .status = AUDIO_ERR_NONE,
                    .sample_rate = s->sample_rate,
                    .channels = s->channels,
                    .format = s->format,
                    .frames_per_burst = srv->burst_frames,
                    .buffer_size_frames = bsz,
                    .buffer_capacity_frames = bcap,
                    .device_id = 7,
                    .sharing_mode = AUDIO_SHARING_SHARED,
                    .perf_mode = AUDIO_PERF_LOW_LATENCY,
                };
                uint8_t out[AUDIO_WIRE_READY_SIZE];
                audio_wire_encode_ready(out, &ready);
                if (sink_send_msg(cfd, srv->is_stream, AUDIO_MSG_READY, hdr.seq,
                                  out, sizeof(out)) != 0) break;
            } else if (hdr.type == AUDIO_MSG_PCM) {
                audio_pcm_hdr_t ph;
                if (audio_wire_decode_pcm_hdr(payload, hdr.payload_bytes,
                                              s->frame_bytes, &ph) != AUDIO_ERR_NONE) {
                    break;
                }
                uint32_t data_bytes = ph.frames * s->frame_bytes;
                if (s->pcm_bytes + data_bytes <= sizeof(s->pcm)) {
                    memcpy(s->pcm + s->pcm_bytes, payload + AUDIO_WIRE_PCM_HDR_SIZE, data_bytes);
                    s->pcm_bytes += data_bytes;
                }
                s->frames_received += ph.frames;
                if (ph.pcm_flags & AUDIO_PCM_FLAG_SILENCE) {
                    s->silence_frames += ph.frames;
                }
                if (srv->inject_route_disconnect_at > 0u) {
                    if (!route_injected && s->frames_received >= srv->inject_route_disconnect_at) {
                        route_injected = 1;
                        uint8_t evbuf[AUDIO_WIRE_EVENT_SIZE];
                        audio_event_info_t ev = {
                            .event_kind = AUDIO_EV_DISCONNECTED, .xrun_count = 0u,
                            .device_id = 7, .focus_state = AUDIO_FOCUS_GAIN,
                            .frames_read = s->frames_received
                        };
                        audio_wire_encode_event(evbuf, &ev);
                        (void)sink_send_msg(cfd, srv->is_stream, AUDIO_MSG_EVENT, 0u,
                                            evbuf, sizeof(evbuf));
                        uint8_t errbuf[64];
                        size_t elen = audio_wire_encode_error(errbuf, sizeof(errbuf),
                                                              AUDIO_ERR_DISCONNECTED, 0,
                                                              "audio device unavailable; PCM dropped");
                        (void)sink_send_msg(cfd, srv->is_stream, AUDIO_MSG_ERROR, hdr.seq,
                                            errbuf, (uint32_t)elen);
                    } else if (route_injected == 1 && ++route_chunks_after >= 2) {
                        route_injected = 2;
                        uint8_t evbuf[AUDIO_WIRE_EVENT_SIZE];
                        audio_event_info_t ev = {
                            .event_kind = AUDIO_EV_ROUTE_CHANGED, .xrun_count = 0u,
                            .device_id = 19, .focus_state = AUDIO_FOCUS_GAIN,
                            .frames_read = s->frames_received
                        };
                        audio_wire_encode_event(evbuf, &ev);
                        (void)sink_send_msg(cfd, srv->is_stream, AUDIO_MSG_EVENT, 0u,
                                            evbuf, sizeof(evbuf));
                    }
                }
                if (hdr.flags & AUDIO_FLAG_WANT_ACK) {
                    uint32_t lag = __atomic_load_n(&srv->hw_lag_frames, __ATOMIC_ACQUIRE);
                    uint64_t f_read = (s->frames_received > lag) ? (s->frames_received - lag) : 0u;
                    audio_ack_info_t ack = {
                        .status = AUDIO_ERR_NONE,
                        .stream_state = AUDIO_STATE_STARTED,
                        .xrun_count = 0u,
                        .focus_state = AUDIO_FOCUS_GAIN,
                        .device_id = 7,
                        .frames_written = s->frames_received,
                        .frames_read = f_read,
                    };
                    uint8_t out[AUDIO_WIRE_ACK_SIZE];
                    audio_wire_encode_ack(out, &ack);
                    if (sink_send_msg(cfd, srv->is_stream, AUDIO_MSG_ACK, hdr.seq,
                                      out, sizeof(out)) != 0) break;
                }
            } else if (hdr.type == AUDIO_MSG_DRAIN || hdr.type == AUDIO_MSG_STATUS ||
                       hdr.type == AUDIO_MSG_CLOSE) {
                if (hdr.type == AUDIO_MSG_DRAIN) s->saw_drain = 1u;
                if (hdr.type == AUDIO_MSG_CLOSE) s->saw_close = 1u;
                audio_ack_info_t ack = {
                    .status = AUDIO_ERR_NONE,
                    .stream_state = (hdr.type == AUDIO_MSG_CLOSE)
                                        ? AUDIO_STATE_CLOSED
                                        : AUDIO_STATE_STARTED,
                    .xrun_count = 0u,
                    .focus_state = AUDIO_FOCUS_GAIN,
                    .device_id = 7,
                    .frames_written = s->frames_received,
                    .frames_read = s->frames_received,
                };
                uint8_t out[AUDIO_WIRE_ACK_SIZE];
                audio_wire_encode_ack(out, &ack);
                (void)sink_send_msg(cfd, srv->is_stream, AUDIO_MSG_ACK, hdr.seq,
                                    out, sizeof(out));
                if (hdr.type == AUDIO_MSG_CLOSE) break;
            }
        }
        close(cfd);
        srv->sessions_done++;
    }
    return NULL;
}

static int sink_start(sink_server_t *srv, const char *path, int is_stream,
                      uint32_t burst, uint32_t max_sessions) {
    memset(srv, 0, sizeof(*srv));
    strncpy(srv->sock_path, path, sizeof(srv->sock_path) - 1u);
    srv->is_stream = is_stream;
    srv->burst_frames = burst;
    srv->max_sessions = max_sessions;
    unlink(path);

    int fd = socket(AF_UNIX, is_stream ? SOCK_STREAM : SOCK_SEQPACKET, 0);
    if (fd < 0) return -1;

    struct sockaddr_un sa;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    strncpy(sa.sun_path, path, sizeof(sa.sun_path) - 1u);
    if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0 || listen(fd, 4) != 0) {
        close(fd);
        return -1;
    }
    srv->listen_fd = fd;
    if (pthread_create(&srv->tid, NULL, sink_thread, srv) != 0) {
        close(fd);
        unlink(path);
        return -1;
    }
    while (!srv->ready) sleep_ms(1);
    return 0;
}

static void sink_stop(sink_server_t *srv) {
    srv->stop = 1;
    pthread_join(srv->tid, NULL);
    if (srv->listen_fd >= 0) close(srv->listen_fd);
    unlink(srv->sock_path);
}

/* ------------------------------------------------------------------ */
/* Signal analysis helpers (RMS, DC offset, Goertzel DFT SNR)         */
/* ------------------------------------------------------------------ */

static double read_sample_norm(const sink_session_t *s, uint32_t frame, uint32_t ch) {
    size_t off = (size_t)frame * (size_t)s->frame_bytes;
    if (s->format == AUDIO_FMT_PCM_F32LE) {
        float f = 0.0f;
        memcpy(&f, s->pcm + off + (size_t)ch * 4u, 4u);
        return (double)f;
    }
    int16_t v = 0;
    memcpy(&v, s->pcm + off + (size_t)ch * 2u, 2u);
    return (double)v / 32768.0;
}

static double goertzel_power_ch(const sink_session_t *s, uint32_t ch,
                                uint32_t start, uint32_t count, double freq) {
    double w = 2.0 * M_PI * freq / (double)s->sample_rate;
    double coeff = 2.0 * cos(w);
    double s1 = 0.0, s2 = 0.0;
    for (uint32_t i = 0u; i < count; i++) {
        double x = read_sample_norm(s, start + i, ch);
        double s0 = x + coeff * s1 - s2;
        s2 = s1;
        s1 = s0;
    }
    return (s1 * s1 + s2 * s2 - coeff * s1 * s2) / ((double)count * (double)count);
}

static void verify_sine_channel(const sink_session_t *s, uint32_t ch,
                                double expect_freq, double expect_amp) {
    uint32_t captured = s->pcm_bytes / s->frame_bytes;
    CHECK(captured >= 2048u);
    if (captured < 2048u) return;

    double sum = 0.0, sum_sq = 0.0;
    for (uint32_t i = 0u; i < captured; i++) {
        double v = read_sample_norm(s, i, ch);
        sum += v;
        sum_sq += v * v;
    }
    double mean = sum / (double)captured;
    double rms = sqrt(sum_sq / (double)captured);
    double expect_rms = expect_amp / sqrt(2.0);
    CHECK(fabs(mean) < 0.01);
    CHECK(fabs(rms - expect_rms) < 0.03);

    double p_sig = goertzel_power_ch(s, ch, 0u, captured, expect_freq);
    double p_lo = goertzel_power_ch(s, ch, 0u, captured, expect_freq * 0.5);
    double p_hi = goertzel_power_ch(s, ch, 0u, captured, expect_freq * 1.5);
    double snr_db = 10.0 * log10((p_sig + 1e-12) / (0.5 * (p_lo + p_hi) + 1e-12));
    CHECK(snr_db > 35.0);
}

/* ------------------------------------------------------------------ */
/* Simulated 23G90 AURemoteIO client + IOThread                       */
/* ------------------------------------------------------------------ */

static mach_port_name_t bootstrap_lookup(const char *name, int64_t *err_out) {
    uint8_t msg[512];
    uint8_t dict[256];
    xw_builder b;
    CHECK(xw_builder_init(&b, dict, sizeof(dict)) == XW_OK);
    CHECK(xw_dict_begin(&b) == XW_OK);
    CHECK(xw_dict_add_uint64(&b, "type", 7u) == XW_OK);
    CHECK(xw_dict_add_uint64(&b, "handle", 0u) == XW_OK);
    CHECK(xw_dict_add_string(&b, "name", name) == XW_OK);
    CHECK(xw_dict_add_uint64(&b, "flags", 0u) == XW_OK);
    CHECK(xw_dict_end(&b) == XW_OK);

    mach_port_name_t reply = MACH_PORT_NULL;
    CHECK(ipc_port_allocate(ipc_task_self(), MACH_PORT_RIGHT_RECEIVE, &reply) == KERN_SUCCESS);

    memset(msg, 0, sizeof(msg));
    mach_msg_header_t *h = (mach_msg_header_t *)msg;
    h->msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE);
    h->msgh_size = (mach_msg_size_t)(sizeof(*h) + xw_builder_len(&b));
    h->msgh_remote_port = SVCHOST_BOOTSTRAP_PORT;
    h->msgh_local_port = reply;
    h->msgh_id = SVCHOST_REQUEST_MSGH_ID | LAUNCHD_ROUTINE_LOOKUP;
    memcpy(msg + sizeof(*h), dict, xw_builder_len(&b));

    CHECK_EQ_I(ipc_msg(msg, MACH_SEND_MSG | MACH_RCV_MSG, h->msgh_size,
                       (uint32_t)sizeof(msg), reply, MACH_MSG_TIMEOUT_NONE,
                       MACH_PORT_NULL, NULL, 0u), MACH_MSG_SUCCESS);
    (void)ipc_port_destroy(ipc_task_self(), reply);

    xw_envelope env;
    xw_reader rd;
    xw_value v;
    int64_t err = -1;
    CHECK(xw_envelope_parse(msg, ((const mach_msg_header_t *)msg)->msgh_size, &env) == XW_OK);
    CHECK(xw_reader_init(&rd, env.payload, env.payload_len, env.descs, env.ndescs) == XW_OK);
    CHECK(xw_dict_find(&rd, "error", &v) == XW_OK);
    CHECK(xw_as_int64(&v, &err) == XW_OK);
    if (err_out) *err_out = err;
    if (err != 0) return MACH_PORT_NULL;

    uint32_t desc_idx = XW_NO_DESC;
    CHECK(xw_dict_find(&rd, "port", &v) == XW_OK);
    CHECK(xw_as_mach_send(&v, &desc_idx) == XW_OK);
    CHECK(desc_idx < env.ndescs);
    return (mach_port_name_t)env.descs[desc_idx].obj;
}

typedef struct {
    mach_port_name_t io_port;
    uint32_t         expected_opaque_ref;
    rio_asbd_t       hw_asbd;
    void            *shm;
    uint32_t         plane_stride;
    rio_asbd_t       hw_in_asbd;
    void            *in_shm;
    uint32_t         in_plane_stride;
    int              expect_in_frames;
    int              expect_out_frames;
    volatile uint32_t in_frames_seen;
    volatile uint32_t in_nonzero_errors;
    double           freq_l;
    double           freq_r;
    double           amp;
    int              emit_silence;
    int              stall_on_second_cb;
    volatile uint32_t callbacks;
    volatile uint32_t frames_rendered;
    volatile int64_t  last_sample_time;
    volatile uint64_t last_in_host_time;
    volatile uint64_t last_out_host_time;
    volatile uint64_t first_out_lead_ticks;
    volatile uint64_t last_out_lead_ticks;
    volatile uint32_t out_host_monotonic_errors;
    pthread_t        tid;
} sim_iothread_t;

static void *sim_iothread_entry(void *arg) {
    sim_iothread_t *io = (sim_iothread_t *)arg;
    uint32_t non_interleaved = (io->hw_asbd.mFormatFlags & RIO_LPCM_FLAG_NON_INTERLEAVED) ? 1u : 0u;
    uint32_t is_float = (io->hw_asbd.mFormatFlags & RIO_LPCM_FLAG_IS_FLOAT) ? 1u : 0u;
    uint32_t ch = io->hw_asbd.mChannelsPerFrame;
    double rate = io->hw_asbd.mSampleRate;
    uint32_t phase_frame = 0u;

    for (;;) {
        union {
            mach_msg_header_t       hdr;
            rio_cb_perform_io_req_t perf;
            uint8_t                 raw[160];
        } rx;
        memset(&rx, 0, sizeof(rx));
        int kr = ipc_msg(&rx, MACH_RCV_MSG, 0u, (uint32_t)sizeof(rx),
                         io->io_port, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL,
                         NULL, 0u);
        if (kr != MACH_MSG_SUCCESS) break;

        if (rx.hdr.msgh_id == RIO_CB_TERMINATE_IO_THREAD) {
            mig_reply_error_t rep;
            memset(&rep, 0, sizeof(rep));
            rep.Head.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0);
            rep.Head.msgh_size = (mach_msg_size_t)sizeof(rep);
            rep.Head.msgh_remote_port = rx.hdr.msgh_remote_port;
            rep.Head.msgh_id = RIO_CB_TERMINATE_IO_THREAD + 100u;
            rep.NDR.int_rep = 1u;
            rep.RetCode = KERN_SUCCESS;
            (void)ipc_service_send(&rep.Head, (uint32_t)sizeof(rep));
            break;
        }

        if (rx.hdr.msgh_id == RIO_CB_PERFORM_IO) {
            CHECK_EQ_U(rx.hdr.msgh_size, sizeof(rio_cb_perform_io_req_t));
            CHECK_EQ_U(rx.perf.opaque_ref, io->expected_opaque_ref);
            uint32_t nframes = rx.perf.out_frames;
            uint32_t in_nframes = rx.perf.in_frames;
            int64_t stime = 0;
            uint64_t in_ht = 0u, out_ht = 0u;
            memcpy(&stime, rx.perf.out_ts, 8u);
            memcpy(&in_ht, rx.perf.in_ts + 8u, 8u);
            memcpy(&out_ht, rx.perf.out_ts + 8u, 8u);
            io->last_sample_time = stime;
            if (io->last_out_host_time != 0u && out_ht <= io->last_out_host_time) {
                __atomic_add_fetch(&io->out_host_monotonic_errors, 1u, __ATOMIC_RELEASE);
            }
            uint64_t lead = (out_ht >= in_ht) ? (out_ht - in_ht) : 0u;
            if (io->callbacks == 0u) {
                __atomic_store_n(&io->first_out_lead_ticks, lead, __ATOMIC_RELEASE);
            }
            __atomic_store_n(&io->last_in_host_time, in_ht, __ATOMIC_RELEASE);
            __atomic_store_n(&io->last_out_host_time, out_ht, __ATOMIC_RELEASE);
            __atomic_store_n(&io->last_out_lead_ticks, lead, __ATOMIC_RELEASE);

            if (io->expect_in_frames) {
                CHECK(in_nframes > 0u);
                if (io->in_shm && in_nframes > 0u) {
                    uint32_t in_bytes = in_nframes * io->hw_in_asbd.mBytesPerFrame;
                    const uint8_t *ib = (const uint8_t *)io->in_shm;
                    uint32_t nz = 0u;
                    for (uint32_t i = 0u; i < in_bytes; i++) {
                        if (ib[i] != 0u) { nz = 1u; break; }
                    }
                    if (nz) __atomic_add_fetch(&io->in_nonzero_errors, 1u, __ATOMIC_RELEASE);
                    /* Poison input shm after reading; server must re-zero before next callback. */
                    memset(io->in_shm, 0xaa, in_bytes);
                }
                __atomic_add_fetch(&io->in_frames_seen, in_nframes, __ATOMIC_RELEASE);
            }
            if (io->expect_out_frames == 0 && io->expect_in_frames) {
                CHECK_EQ_U(nframes, 0u);
            }

            if (nframes == 0u) {
                /* Input-only callback: nothing to render to output shm. */
            } else if (io->emit_silence) {
                /* Fill shm with poison bytes; server must ignore them when out_is_silent=1. */
                memset(io->shm, 0x5a, nframes * io->hw_asbd.mBytesPerFrame);
            } else if (non_interleaved) {
                uint8_t *base = (uint8_t *)io->shm;
                for (uint32_t i = 0u; i < nframes; i++) {
                    double t = (double)(phase_frame + i) / rate;
                    double sl = io->amp * sin(2.0 * M_PI * io->freq_l * t);
                    double sr = io->amp * sin(2.0 * M_PI * io->freq_r * t);
                    if (is_float) {
                        float fl = (float)sl, fr = (float)sr;
                        memcpy(base + 0u * io->plane_stride + i * 4u, &fl, 4u);
                        if (ch >= 2u) memcpy(base + 1u * io->plane_stride + i * 4u, &fr, 4u);
                    } else {
                        int16_t il = (int16_t)llround(sl * 32767.0);
                        int16_t ir = (int16_t)llround(sr * 32767.0);
                        memcpy(base + 0u * io->plane_stride + i * 2u, &il, 2u);
                        if (ch >= 2u) memcpy(base + 1u * io->plane_stride + i * 2u, &ir, 2u);
                    }
                }
            } else {
                uint8_t *base = (uint8_t *)io->shm;
                for (uint32_t i = 0u; i < nframes; i++) {
                    double t = (double)(phase_frame + i) / rate;
                    double sl = io->amp * sin(2.0 * M_PI * io->freq_l * t);
                    double sr = io->amp * sin(2.0 * M_PI * io->freq_r * t);
                    if (is_float) {
                        float fl = (float)sl, fr = (float)sr;
                        memcpy(base + (i * ch + 0u) * 4u, &fl, 4u);
                        if (ch >= 2u) memcpy(base + (i * ch + 1u) * 4u, &fr, 4u);
                    } else {
                        int16_t il = (int16_t)llround(sl * 32767.0);
                        int16_t ir = (int16_t)llround(sr * 32767.0);
                        memcpy(base + (i * ch + 0u) * 2u, &il, 2u);
                        if (ch >= 2u) memcpy(base + (i * ch + 1u) * 2u, &ir, 2u);
                    }
                }
            }

            phase_frame += nframes;
            __atomic_add_fetch(&io->frames_rendered, nframes, __ATOMIC_RELEASE);
            uint32_t cb_num = __atomic_add_fetch(&io->callbacks, 1u, __ATOMIC_RELEASE);

            if (io->stall_on_second_cb && cb_num >= 2u) {
                /* Intentionally drop the PerformIO reply to exercise pump deadline. */
                if (rx.hdr.msgh_remote_port != MACH_PORT_NULL) {
                    (void)ipc_port_deallocate(ipc_task_self(), rx.hdr.msgh_remote_port);
                }
                continue;
            }

            rio_cb_perform_io_rep_t rep;
            memset(&rep, 0, sizeof(rep));
            rep.head.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0);
            rep.head.msgh_size = (mach_msg_size_t)sizeof(rep);
            rep.head.msgh_remote_port = rx.hdr.msgh_remote_port;
            rep.head.msgh_id = RIO_CB_PERFORM_IO + 100u;
            rep.ndr.int_rep = 1u;
            rep.ret_code = KERN_SUCCESS;
            rep.out_is_silent = io->emit_silence ? 1u : 0u;
            (void)ipc_service_send(&rep.head, (uint32_t)sizeof(rep));
        }
    }
    return NULL;
}

typedef struct {
    mach_port_name_t server_port;
    mach_port_name_t event_port;
    uint32_t         opaque_ref;
    uint32_t         client_id;
    rio_asbd_t       hw_out_asbd;
    rio_asbd_t       hw_in_asbd;
    uintptr_t        shm_addr;
    size_t           shm_size;
    uint32_t         plane_stride;
    uintptr_t        in_shm_addr;
    size_t           in_shm_size;
    uint32_t         in_plane_stride;
} sim_client_t;

static int mig_rpc(mach_port_name_t server_port, void *buf, uint32_t send_size,
                   uint32_t rcv_cap) {
    mach_port_name_t reply = MACH_PORT_NULL;
    if (ipc_port_allocate(ipc_task_self(), MACH_PORT_RIGHT_RECEIVE, &reply) != KERN_SUCCESS) {
        return KERN_RESOURCE_SHORTAGE;
    }
    mach_msg_header_t *h = (mach_msg_header_t *)buf;
    h->msgh_remote_port = server_port;
    h->msgh_local_port = reply;
    int kr = ipc_msg(buf, MACH_SEND_MSG | MACH_RCV_MSG, send_size, rcv_cap,
                     reply, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL, NULL, 0u);
    (void)ipc_port_destroy(ipc_task_self(), reply);
    return kr;
}

static void sim_open(sim_client_t *c, mach_port_name_t srv_port, uint32_t opaque_ref) {
    memset(c, 0, sizeof(*c));
    c->server_port = srv_port;
    c->opaque_ref = opaque_ref;

    /* 88000: GetServerPID */
    union {
        mach_msg_header_t     req;
        rio_mig_get_pid_rep_t rep;
        uint8_t               raw[128];
    } m0;
    memset(&m0, 0, sizeof(m0));
    m0.req.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE);
    m0.req.msgh_size = (mach_msg_size_t)sizeof(mach_msg_header_t);
    m0.req.msgh_id = RIO_MIG_GET_SERVER_PID;
    CHECK_EQ_I(mig_rpc(srv_port, &m0, (uint32_t)sizeof(mach_msg_header_t), sizeof(m0)),
               MACH_MSG_SUCCESS);
    CHECK_EQ_U(m0.rep.head.msgh_id, RIO_MIG_GET_SERVER_PID + 100u);
    CHECK_EQ_U(m0.rep.head.msgh_size, sizeof(rio_mig_get_pid_rep_t));
    CHECK_EQ_I(m0.rep.ret_code, KERN_SUCCESS);
    CHECK_EQ_U(m0.rep.server_pid, (uint32_t)getpid());

    /* Create client event port (receive + send) and send 88001 Open */
    CHECK_EQ_I(ipc_port_allocate(ipc_task_self(), MACH_PORT_RIGHT_RECEIVE, &c->event_port),
               KERN_SUCCESS);
    CHECK_EQ_I(ipc_port_insert_right(ipc_task_self(), c->event_port, c->event_port,
                                     MACH_MSG_TYPE_MAKE_SEND), KERN_SUCCESS);

    union {
        rio_mig_open_req_t req;
        rio_mig_open_rep_t rep;
        uint8_t            raw[128];
    } m1;
    memset(&m1, 0, sizeof(m1));
    m1.req.base.header.msgh_bits =
        MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE) |
        MACH_MSGH_BITS_COMPLEX;
    m1.req.base.header.msgh_size = (mach_msg_size_t)sizeof(m1.req);
    m1.req.base.header.msgh_id = RIO_MIG_OPEN;
    m1.req.base.body.msgh_descriptor_count = 1u;
    m1.req.event_port.name = c->event_port;
    m1.req.event_port.disposition = MACH_MSG_TYPE_COPY_SEND;
    m1.req.event_port.type = MACH_MSG_PORT_DESCRIPTOR;
    m1.req.ndr.int_rep = 1u;
    m1.req.opaque_ref = opaque_ref;
    m1.req.personality = 0u;
    m1.req.session_id = 0u;

    CHECK_EQ_I(mig_rpc(srv_port, &m1, (uint32_t)sizeof(m1.req), sizeof(m1)),
               MACH_MSG_SUCCESS);
    CHECK_EQ_U(m1.rep.head.msgh_id, RIO_MIG_OPEN + 100u);
    CHECK_EQ_U(m1.rep.head.msgh_size, sizeof(rio_mig_open_rep_t));
    CHECK_EQ_I(m1.rep.ret_code, KERN_SUCCESS);
    CHECK(m1.rep.client_id != 0u);
    c->client_id = m1.rep.client_id;
}

static void check_init_layout(const rio_mig_init_rep_t *rep, int expect_stereo) {
    /* Independent 23G90 fixture: ParseLayouts reads a slot ID, then Read
     * reads the tag, bitmap and number of 20-byte descriptions, in order. */
    static const uint8_t stereo[] = {
        0x01, 0x00, 0x00, 0x80,  /* output slot, not input (0x80000002) */
        0x02, 0x00, 0x65, 0x00,  /* Stereo: 101 << 16 | 2 */
        0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00,
    };
    uint64_t address = rep->layout_ool.address;
    uint32_t size = rep->layout_ool.size;
    CHECK_EQ_U(rep->layout_ool.type, MACH_MSG_OOL_DESCRIPTOR);
    CHECK_EQ_U(rep->layout_ool_size, size);
    CHECK_EQ_U(size, expect_stereo ? sizeof(stereo) : 0u);
    CHECK_EQ_U(address != 0u, expect_stereo);
    if (address && size) {
        if (size == sizeof(stereo)) {
            CHECK(memcmp((const void *)(uintptr_t)address, stereo, size) == 0);
        }
        CHECK_EQ_I(mach_vm_deallocate(ipc_task_self(), address, size), KERN_SUCCESS);
    }
}

static void sim_initialize(sim_client_t *c, const rio_asbd_t *req_asbd,
                           uint32_t enable_flags, int expect_stereo_layout) {
    union {
        rio_mig_init_req_t req;
        rio_mig_init_rep_t rep;
        uint8_t            raw[256];
    } m;
    memset(&m, 0, sizeof(m));
    m.req.head.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE);
    m.req.head.msgh_size = (mach_msg_size_t)sizeof(m.req);
    m.req.head.msgh_id = RIO_MIG_INITIALIZE;
    m.req.ndr.int_rep = 1u;
    m.req.client_id = c->client_id;
    m.req.enable_flags = enable_flags;
    memcpy(m.req.out_asbd, req_asbd, sizeof(*req_asbd));
    memcpy(m.req.in_asbd, req_asbd, sizeof(*req_asbd));

    CHECK_EQ_I(mig_rpc(c->server_port, &m, (uint32_t)sizeof(m.req), sizeof(m)),
               MACH_MSG_SUCCESS);
    CHECK_EQ_U(m.rep.base.header.msgh_id, RIO_MIG_INITIALIZE + 100u);
    CHECK((m.rep.base.header.msgh_bits & MACH_MSGH_BITS_COMPLEX) != 0u);
    CHECK_EQ_U(m.rep.base.header.msgh_size, sizeof(rio_mig_init_rep_t));
    CHECK_EQ_U(m.rep.base.body.msgh_descriptor_count, 3u);
    check_init_layout(&m.rep, expect_stereo_layout);
    CHECK_EQ_U(m.rep.max_frames_per_slice, RIO_DEFAULT_MAX_SLICE_FRAMES);
    CHECK_EQ_U(m.rep.out_mem_port.type, MACH_MSG_PORT_DESCRIPTOR);
    CHECK_EQ_U(m.rep.out_mem_port.disposition, MACH_MSG_TYPE_PORT_SEND);
    CHECK_EQ_U(m.rep.in_mem_port.type, MACH_MSG_PORT_DESCRIPTOR);
    CHECK_EQ_U(m.rep.in_mem_port.disposition, MACH_MSG_TYPE_PORT_SEND);

    memcpy(&c->hw_out_asbd, m.rep.hw_out_asbd, sizeof(c->hw_out_asbd));
    memcpy(&c->hw_in_asbd, m.rep.hw_in_asbd, sizeof(c->hw_in_asbd));
    uint32_t nplanes = 0u;
    CHECK(audio_remoteio_shm_layout(&c->hw_out_asbd, &c->plane_stride, &nplanes, &c->shm_size) > 0u);

    /* Exact 23G90 SharableMemoryBlock::InitClient vm_map call! */
    c->shm_addr = 0u;
    CHECK_EQ_I(vm_map(ipc_task_self(), &c->shm_addr, c->shm_size, 0xfu,
                      1 /* VM_FLAGS_ANYWHERE */, m.rep.out_mem_port.name,
                      0u, 0, 3 /* RW */, 3 /* RW */, 1), KERN_SUCCESS);
    CHECK(c->shm_addr != 0u);

    if ((enable_flags & 1u) != 0u) {
        uint32_t in_nplanes = 0u;
        CHECK(audio_remoteio_shm_layout(&c->hw_in_asbd, &c->in_plane_stride,
                                        &in_nplanes, &c->in_shm_size) > 0u);
        c->in_shm_addr = 0u;
        CHECK_EQ_I(vm_map(ipc_task_self(), &c->in_shm_addr, c->in_shm_size, 0xfu,
                          1 /* VM_FLAGS_ANYWHERE */, m.rep.in_mem_port.name,
                          0u, 0, 3 /* RW */, 3 /* RW */, 1), KERN_SUCCESS);
        CHECK(c->in_shm_addr != 0u);
    }

    /* Release client's mem_entry send rights (matches ~MachClientToken / Cleanup). */
    CHECK_EQ_I(ipc_port_deallocate(ipc_task_self(), m.rep.out_mem_port.name), KERN_SUCCESS);
    CHECK_EQ_I(ipc_port_deallocate(ipc_task_self(), m.rep.in_mem_port.name), KERN_SUCCESS);
}

static int32_t sim_start(sim_client_t *c, sim_iothread_t *io, double freq_l,
                         double freq_r, double amp, int emit_silence) {
    /* 88005 PreStart */
    union {
        rio_mig_client_req_t   req;
        rio_mig_prestart_rep_t rep;
        uint8_t                raw[128];
    } m5;
    memset(&m5, 0, sizeof(m5));
    m5.req.head.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE);
    m5.req.head.msgh_size = (mach_msg_size_t)sizeof(m5.req);
    m5.req.head.msgh_id = RIO_MIG_PRESTART;
    m5.req.ndr.int_rep = 1u;
    m5.req.client_id = c->client_id;
    CHECK_EQ_I(mig_rpc(c->server_port, &m5, (uint32_t)sizeof(m5.req), sizeof(m5)),
               MACH_MSG_SUCCESS);
    CHECK_EQ_U(m5.rep.head.msgh_id, RIO_MIG_PRESTART + 100u);
    CHECK_EQ_U(m5.rep.head.msgh_size, sizeof(rio_mig_prestart_rep_t));
    CHECK_EQ_I(m5.rep.ret_code, KERN_SUCCESS);
    CHECK_EQ_U(m5.rep.needs_reinit, 0u);

    /* 88007 fetchWorkgroup (returns KERN_FAILURE -> client cleanly skips workgroup) */
    union {
        rio_mig_client_req_t req;
        mig_reply_error_t    rep;
        uint8_t              raw[128];
    } m7;
    memset(&m7, 0, sizeof(m7));
    m7.req.head.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE);
    m7.req.head.msgh_size = (mach_msg_size_t)sizeof(m7.req);
    m7.req.head.msgh_id = RIO_MIG_GET_WORKGROUP;
    m7.req.ndr.int_rep = 1u;
    m7.req.client_id = c->client_id;
    CHECK_EQ_I(mig_rpc(c->server_port, &m7, (uint32_t)sizeof(m7.req), sizeof(m7)),
               MACH_MSG_SUCCESS);
    CHECK_EQ_U(m7.rep.Head.msgh_id, RIO_MIG_GET_WORKGROUP + 100u);
    CHECK(m7.rep.RetCode != KERN_SUCCESS);

    /* Create io_port and launch simulated AURemoteIO::IOThread */
    memset(io, 0, sizeof(*io));
    CHECK_EQ_I(ipc_port_allocate(ipc_task_self(), MACH_PORT_RIGHT_RECEIVE, &io->io_port),
               KERN_SUCCESS);
    CHECK_EQ_I(ipc_port_insert_right(ipc_task_self(), io->io_port, io->io_port,
                                     MACH_MSG_TYPE_MAKE_SEND), KERN_SUCCESS);
    io->expected_opaque_ref = c->opaque_ref;
    io->hw_asbd = c->hw_out_asbd;
    io->shm = (void *)c->shm_addr;
    io->plane_stride = c->plane_stride;
    io->hw_in_asbd = c->hw_in_asbd;
    io->in_shm = (void *)c->in_shm_addr;
    io->in_plane_stride = c->in_plane_stride;
    io->expect_in_frames = (c->in_shm_addr != 0u) ? 1 : 0;
    io->expect_out_frames = (freq_l > 0.0 || emit_silence) ? 1 : 0;
    io->freq_l = freq_l;
    io->freq_r = freq_r;
    io->amp = amp;
    io->emit_silence = emit_silence;
    CHECK_EQ_I(pthread_create(&io->tid, NULL, sim_iothread_entry, io), 0);

    /* 88008 _AUIOClient_StartIO */
    union {
        rio_mig_start_req_t req;
        rio_mig_start_rep_t rep;
        uint8_t             raw[128];
    } m8;
    memset(&m8, 0, sizeof(m8));
    m8.req.base.header.msgh_bits =
        MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE) |
        MACH_MSGH_BITS_COMPLEX;
    m8.req.base.header.msgh_size = (mach_msg_size_t)sizeof(m8.req);
    m8.req.base.header.msgh_id = RIO_MIG_START_IO;
    m8.req.base.body.msgh_descriptor_count = 1u;
    m8.req.io_port.name = io->io_port;
    m8.req.io_port.disposition = MACH_MSG_TYPE_COPY_SEND;
    m8.req.io_port.type = MACH_MSG_PORT_DESCRIPTOR;
    m8.req.ndr.int_rep = 1u;
    m8.req.client_id = c->client_id;

    CHECK_EQ_I(mig_rpc(c->server_port, &m8, (uint32_t)sizeof(m8.req), sizeof(m8)),
               MACH_MSG_SUCCESS);
    CHECK_EQ_U(m8.rep.head.msgh_id, RIO_MIG_START_IO + 100u);
    CHECK_EQ_U(m8.rep.head.msgh_size, sizeof(rio_mig_start_rep_t));
    CHECK_EQ_I(m8.rep.ret_code, KERN_SUCCESS);

    if (m8.rep.out_status != 0) {
        /* Tear down IOThread cleanly just like AURemoteIO::Start error path */
        rio_mig_client_req_t term;
        memset(&term, 0, sizeof(term));
        term.head.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE);
        term.head.msgh_size = (mach_msg_size_t)sizeof(term);
        term.head.msgh_id = RIO_CB_TERMINATE_IO_THREAD;
        term.ndr.int_rep = 1u;
        term.client_id = c->opaque_ref;
        (void)mig_rpc(io->io_port, &term, (uint32_t)sizeof(term), sizeof(term));
        pthread_join(io->tid, NULL);
        (void)ipc_port_destroy(ipc_task_self(), io->io_port);
        io->io_port = MACH_PORT_NULL;
    }
    return m8.rep.out_status;
}

static void sim_stop(sim_client_t *c, sim_iothread_t *io) {
    /* 88009 StopIO */
    union {
        rio_mig_client_req_t req;
        mig_reply_error_t    rep;
        uint8_t              raw[128];
    } m9;
    memset(&m9, 0, sizeof(m9));
    m9.req.head.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE);
    m9.req.head.msgh_size = (mach_msg_size_t)sizeof(m9.req);
    m9.req.head.msgh_id = RIO_MIG_STOP_IO;
    m9.req.ndr.int_rep = 1u;
    m9.req.client_id = c->client_id;
    CHECK_EQ_I(mig_rpc(c->server_port, &m9, (uint32_t)sizeof(m9.req), sizeof(m9)),
               MACH_MSG_SUCCESS);
    CHECK_EQ_U(m9.rep.Head.msgh_id, RIO_MIG_STOP_IO + 100u);
    CHECK_EQ_I(m9.rep.RetCode, KERN_SUCCESS);

    /* 89001 TerminateOwnIOThread directly to client's io_port */
    union {
        rio_mig_client_req_t req;
        mig_reply_error_t    rep;
        uint8_t              raw[128];
    } mt;
    memset(&mt, 0, sizeof(mt));
    mt.req.head.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE);
    mt.req.head.msgh_size = (mach_msg_size_t)sizeof(mt.req);
    mt.req.head.msgh_id = RIO_CB_TERMINATE_IO_THREAD;
    mt.req.ndr.int_rep = 1u;
    mt.req.client_id = c->opaque_ref;
    CHECK_EQ_I(mig_rpc(io->io_port, &mt, (uint32_t)sizeof(mt.req), sizeof(mt)),
               MACH_MSG_SUCCESS);
    CHECK_EQ_U(mt.rep.Head.msgh_id, RIO_CB_TERMINATE_IO_THREAD + 100u);
    CHECK_EQ_I(mt.rep.RetCode, KERN_SUCCESS);

    pthread_join(io->tid, NULL);
    CHECK_EQ_I(ipc_port_destroy(ipc_task_self(), io->io_port), KERN_SUCCESS);
    io->io_port = MACH_PORT_NULL;
}

static void sim_uninitialize(sim_client_t *c) {
    if (c->shm_addr) {
        CHECK_EQ_I(mach_vm_deallocate(ipc_task_self(), c->shm_addr, c->shm_size), KERN_SUCCESS);
        c->shm_addr = 0u;
        c->shm_size = 0u;
    }
    if (c->in_shm_addr) {
        CHECK_EQ_I(mach_vm_deallocate(ipc_task_self(), c->in_shm_addr, c->in_shm_size), KERN_SUCCESS);
        c->in_shm_addr = 0u;
        c->in_shm_size = 0u;
    }
    union {
        rio_mig_client_req_t req;
        mig_reply_error_t    rep;
        uint8_t              raw[128];
    } m4;
    memset(&m4, 0, sizeof(m4));
    m4.req.head.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE);
    m4.req.head.msgh_size = (mach_msg_size_t)sizeof(m4.req);
    m4.req.head.msgh_id = RIO_MIG_UNINITIALIZE;
    m4.req.ndr.int_rep = 1u;
    m4.req.client_id = c->client_id;
    CHECK_EQ_I(mig_rpc(c->server_port, &m4, (uint32_t)sizeof(m4.req), sizeof(m4)),
               MACH_MSG_SUCCESS);
    CHECK_EQ_U(m4.rep.Head.msgh_id, RIO_MIG_UNINITIALIZE + 100u);
    CHECK_EQ_I(m4.rep.RetCode, KERN_SUCCESS);
}

static void sim_close(sim_client_t *c) {
    union {
        rio_mig_client_req_t req;
        mig_reply_error_t    rep;
        uint8_t              raw[128];
    } m2;
    memset(&m2, 0, sizeof(m2));
    m2.req.head.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE);
    m2.req.head.msgh_size = (mach_msg_size_t)sizeof(m2.req);
    m2.req.head.msgh_id = RIO_MIG_CLOSE;
    m2.req.ndr.int_rep = 1u;
    m2.req.client_id = c->client_id;
    CHECK_EQ_I(mig_rpc(c->server_port, &m2, (uint32_t)sizeof(m2.req), sizeof(m2)),
               MACH_MSG_SUCCESS);
    CHECK_EQ_U(m2.rep.Head.msgh_id, RIO_MIG_CLOSE + 100u);
    CHECK_EQ_I(m2.rep.RetCode, KERN_SUCCESS);

    if (c->event_port != MACH_PORT_NULL) {
        CHECK_EQ_I(ipc_port_destroy(ipc_task_self(), c->event_port), KERN_SUCCESS);
        c->event_port = MACH_PORT_NULL;
    }
}

static rio_asbd_t make_asbd(uint32_t rate, uint32_t ch, int is_float, int non_interleaved) {
    uint32_t bps = is_float ? 4u : 2u;
    uint32_t bpf = non_interleaved ? bps : (bps * ch);
    rio_asbd_t a = {
        .mSampleRate = (double)rate,
        .mFormatID = RIO_FORMAT_LINEAR_PCM,
        .mFormatFlags = (is_float ? RIO_LPCM_FLAG_IS_FLOAT : RIO_LPCM_FLAG_IS_SIGNED_INT) |
                        RIO_LPCM_FLAG_IS_PACKED |
                        (non_interleaved ? RIO_LPCM_FLAG_NON_INTERLEAVED : 0u),
        .mBytesPerPacket = bpf,
        .mFramesPerPacket = 1u,
        .mBytesPerFrame = bpf,
        .mChannelsPerFrame = ch,
        .mBitsPerChannel = bps * 8u,
        .mReserved = 0u,
    };
    return a;
}

static void wait_frames(sim_iothread_t *io, uint32_t target) {
    for (int i = 0; i < 300; i++) {
        if (__atomic_load_n(&io->frames_rendered, __ATOMIC_ACQUIRE) >= target) break;
        sleep_ms(5);
    }
}

/* ------------------------------------------------------------------ */
/* Test scenarios                                                     */
/* ------------------------------------------------------------------ */

static void test_gating_and_bootstrap(const char *sock_path) {
    unsigned base_threads = count_threads();
    int64_t err = 0;

    /* 1. Unset IOSWINE_AUDIO_SOCK -> no-op, 0 threads, service unregistered. */
    g_env_audio_sock = NULL;
    g_env_audio_remoteio = NULL;
    CHECK_EQ_I(audio_remoteio_init(), KERN_SUCCESS);
    CHECK_EQ_U(count_threads(), base_threads);
    CHECK_EQ_U(bootstrap_lookup(AUDIO_REMOTEIO_SERVICE_NAME, &err), MACH_PORT_NULL);
    CHECK_EQ_I(err, 124);

    /* 2. Explicitly disabled with IOSWINE_AUDIO_REMOTEIO=0 -> no-op. */
    g_env_audio_sock = sock_path;
    g_env_audio_remoteio = "0";
    CHECK_EQ_I(audio_remoteio_init(), KERN_SUCCESS);
    CHECK_EQ_U(count_threads(), base_threads);

    /* 3. Enabled via IOSWINE_AUDIO_SOCK -> registers service, spawns 1 listener thread. */
    g_env_audio_remoteio = NULL;
    CHECK_EQ_I(audio_remoteio_init(), KERN_SUCCESS);
    CHECK_EQ_U(count_threads(), base_threads + 1u);
    /* Idempotent second call must not spawn another thread. */
    CHECK_EQ_I(audio_remoteio_init(), KERN_SUCCESS);
    CHECK_EQ_U(count_threads(), base_threads + 1u);

    mach_port_name_t srv = bootstrap_lookup(AUDIO_REMOTEIO_SERVICE_NAME, &err);
    CHECK_EQ_I(err, 0);
    CHECK(srv != MACH_PORT_NULL);

    /* 4. Missing helper: StartIO must fail fast with -10863, never fake OK. */
    unlink(sock_path);
    sim_client_t cli;
    sim_open(&cli, srv, 0x101u);
    /* AUIOElement's initial ASBD before mpv sets any properties (23G90). */
    rio_asbd_t asbd = make_asbd(44100u, 2u, 1, 1);
    sim_initialize(&cli, &asbd, 2u, 1);
    sim_iothread_t io;
    int32_t st = sim_start(&cli, &io, 440.0, 440.0, 0.25, 0);
    CHECK_EQ_I(st, RIO_OSSTATUS_CANNOT_DO);
    sim_uninitialize(&cli);
    sim_close(&cli);
    CHECK_EQ_I(ipc_port_deallocate(ipc_task_self(), srv), KERN_SUCCESS);
}

static void test_format_burst(mach_port_name_t srv, const char *sock_path,
                              int is_stream, uint32_t rate, int is_float,
                              int non_interleaved, double freq_l, double freq_r,
                              uint32_t burst, uint32_t target_frames, int restart) {
    sink_server_t sink;
    CHECK_EQ_I(sink_start(&sink, sock_path, is_stream, burst, restart ? 2u : 1u), 0);

    sim_client_t cli;
    sim_open(&cli, srv, 0x200u + rate);
    rio_asbd_t asbd = make_asbd(rate, 2u, is_float, non_interleaved);
    sim_initialize(&cli, &asbd, 2u, 1);
    CHECK_EQ_U((uint32_t)cli.hw_out_asbd.mSampleRate, rate);
    CHECK_EQ_U(cli.hw_out_asbd.mChannelsPerFrame, 2u);
    CHECK_EQ_U(cli.hw_out_asbd.mFormatFlags, asbd.mFormatFlags);

    for (int run = 0; run < (restart ? 2 : 1); run++) {
        sim_iothread_t io;
        CHECK_EQ_I(sim_start(&cli, &io, freq_l, freq_r, 0.25, 0), 0);
        wait_frames(&io, target_frames);
        sim_stop(&cli, &io);

        uint32_t rendered = __atomic_load_n(&io.frames_rendered, __ATOMIC_ACQUIRE);
        uint32_t cbs = __atomic_load_n(&io.callbacks, __ATOMIC_ACQUIRE);
        CHECK(cbs >= target_frames / burst);
        CHECK(rendered >= target_frames);

        /* Wait briefly for sink to finish processing CLOSE */
        for (int w = 0; w < 100 && sink.sessions_done <= (uint32_t)run; w++) sleep_ms(5);
        CHECK(sink.sessions_done > (uint32_t)run);
        const sink_session_t *s = &sink.sessions[run];
        CHECK_EQ_U(s->sample_rate, rate);
        CHECK_EQ_U(s->channels, 2u);
        CHECK_EQ_U(s->format, is_float ? AUDIO_FMT_PCM_F32LE : AUDIO_FMT_PCM_S16LE);
        CHECK_EQ_U(s->frames_received, rendered);
        CHECK_EQ_U(s->saw_drain, 1u);
        CHECK_EQ_U(s->saw_close, 1u);
        CHECK_EQ_U(s->xruns, 0u);
        verify_sine_channel(s, 0u, freq_l, 0.25);
        verify_sine_channel(s, 1u, freq_r, 0.25);
    }

    sim_uninitialize(&cli);
    sim_close(&cli);
    sink_stop(&sink);
}

static void test_silence_and_misc_migs(mach_port_name_t srv, const char *sock_path) {
    sink_server_t sink;
    CHECK_EQ_I(sink_start(&sink, sock_path, 0, 512u, 1u), 0);

    sim_client_t cli;
    sim_open(&cli, srv, 0x333u);

    /* Exotic big-endian 24-bit ASBD -> server negotiates canonical 48k stereo F32LE interleaved. */
    rio_asbd_t exotic = {
        .mSampleRate = 96000.0,
        .mFormatID = RIO_FORMAT_LINEAR_PCM,
        .mFormatFlags = RIO_LPCM_FLAG_IS_SIGNED_INT | RIO_LPCM_FLAG_IS_BIG_ENDIAN,
        .mBytesPerPacket = 9u,
        .mFramesPerPacket = 1u,
        .mBytesPerFrame = 9u,
        .mChannelsPerFrame = 3u,
        .mBitsPerChannel = 24u,
        .mReserved = 0u,
    };
    sim_initialize(&cli, &exotic, 2u, 1);
    CHECK_EQ_U((uint32_t)cli.hw_out_asbd.mSampleRate, 48000u);
    CHECK_EQ_U(cli.hw_out_asbd.mChannelsPerFrame, 2u);
    CHECK_EQ_U(cli.hw_out_asbd.mBitsPerChannel, 32u);
    CHECK((cli.hw_out_asbd.mFormatFlags & RIO_LPCM_FLAG_IS_FLOAT) != 0u);
    CHECK((cli.hw_out_asbd.mFormatFlags & RIO_LPCM_FLAG_NON_INTERLEAVED) == 0u);

    /* Silence flag test: client fills shm with 0x5a but returns out_is_silent=1. */
    sim_iothread_t io;
    CHECK_EQ_I(sim_start(&cli, &io, 440.0, 440.0, 0.25, 1), 0);
    wait_frames(&io, 2048u);
    sim_stop(&cli, &io);
    for (int w = 0; w < 100 && sink.sessions_done < 1u; w++) sleep_ms(5);
    CHECK_EQ_U(sink.sessions_done, 1u);
    const sink_session_t *s = &sink.sessions[0];
    CHECK(s->frames_received >= 2048u);
    CHECK_EQ_U(s->silence_frames, s->frames_received);
    int all_zero = 1;
    for (uint32_t i = 0u; i < s->pcm_bytes; i++) {
        if (s->pcm[i] != 0u) { all_zero = 0; break; }
    }
    CHECK(all_zero == 1);

    /* 88014 GetProperty -> InvalidProperty (-10879) */
    union {
        rio_mig_get_prop_req_t req;
        mig_reply_error_t      rep;
        uint8_t                raw[128];
    } m14;
    memset(&m14, 0, sizeof(m14));
    m14.req.head.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE);
    m14.req.head.msgh_size = (mach_msg_size_t)sizeof(m14.req);
    m14.req.head.msgh_id = RIO_MIG_GET_PROPERTY;
    m14.req.ndr.int_rep = 1u;
    m14.req.client_id = cli.client_id;
    m14.req.scope = 0u;
    m14.req.prop_id = 0x7e6u;
    CHECK_EQ_I(mig_rpc(srv, &m14, (uint32_t)sizeof(m14.req), sizeof(m14)), MACH_MSG_SUCCESS);
    CHECK_EQ_U(m14.rep.Head.msgh_id, RIO_MIG_GET_PROPERTY + 100u);
    CHECK_EQ_I(m14.rep.RetCode, RIO_OSSTATUS_INVALID_PROP);

    /* 88015 SetProperty with OOL buffer -> KERN_SUCCESS (and no leak) */
    uint8_t prop_payload[16] = { 1, 2, 3, 4 };
    union {
        rio_mig_set_prop_req_t req;
        mig_reply_error_t      rep;
        uint8_t                raw[128];
    } m15;
    memset(&m15, 0, sizeof(m15));
    m15.req.base.header.msgh_bits =
        MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE) |
        MACH_MSGH_BITS_COMPLEX;
    m15.req.base.header.msgh_size = (mach_msg_size_t)sizeof(m15.req);
    m15.req.base.header.msgh_id = RIO_MIG_SET_PROPERTY;
    m15.req.base.body.msgh_descriptor_count = 1u;
    uint64_t paddr = (uintptr_t)prop_payload;
    uint32_t psz = (uint32_t)sizeof(prop_payload);
    memcpy(m15.req.data_ool + 0, &paddr, 8u);
    m15.req.data_ool[11] = MACH_MSG_OOL_DESCRIPTOR;
    memcpy(m15.req.data_ool + 12, &psz, 4u);
    m15.req.ndr.int_rep = 1u;
    m15.req.client_id = cli.client_id;
    m15.req.scope = 0u;
    m15.req.prop_id = 0x7e6u;
    m15.req.data_size = psz;
    CHECK_EQ_I(mig_rpc(srv, &m15, (uint32_t)sizeof(m15.req), sizeof(m15)), MACH_MSG_SUCCESS);
    CHECK_EQ_U(m15.rep.Head.msgh_id, RIO_MIG_SET_PROPERTY + 100u);
    CHECK_EQ_I(m15.rep.RetCode, KERN_SUCCESS);

    /* Unknown MIG ID 88099 -> MIG_BAD_ID (-301) */
    union {
        mach_msg_header_t req;
        mig_reply_error_t rep;
        uint8_t           raw[128];
    } mu;
    memset(&mu, 0, sizeof(mu));
    mu.req.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE);
    mu.req.msgh_size = (mach_msg_size_t)sizeof(mach_msg_header_t);
    mu.req.msgh_id = 88099u;
    CHECK_EQ_I(mig_rpc(srv, &mu, (uint32_t)sizeof(mach_msg_header_t), sizeof(mu)), MACH_MSG_SUCCESS);
    CHECK_EQ_U(mu.rep.Head.msgh_id, 88199u);
    CHECK_EQ_I(mu.rep.RetCode, -301);

    sink_stop(&sink);

    /* 88010 StopIOAsync (one-way, called when AudioOutputUnitStop runs on IOThread) */
    sink_server_t sink_async;
    CHECK_EQ_I(sink_start(&sink_async, sock_path, 0, 512u, 1u), 0);
    sim_iothread_t io_async;
    CHECK_EQ_I(sim_start(&cli, &io_async, 440.0, 440.0, 0.25, 0), 0);
    wait_frames(&io_async, 1024u);
    {
        rio_mig_client_req_t m10;
        memset(&m10, 0, sizeof(m10));
        m10.head.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
        m10.head.msgh_size = (mach_msg_size_t)sizeof(m10);
        m10.head.msgh_remote_port = srv;
        m10.head.msgh_local_port = MACH_PORT_NULL;
        m10.head.msgh_id = RIO_MIG_STOP_IO_ASYNC;
        m10.ndr.int_rep = 1u;
        m10.client_id = cli.client_id;
        CHECK_EQ_I(ipc_msg(&m10, MACH_SEND_MSG, (uint32_t)sizeof(m10), 0u,
                           MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE,
                           MACH_PORT_NULL, NULL, 0u), MACH_MSG_SUCCESS);
    }
    for (int w = 0; w < 200; w++) {
        audio_remoteio_stats_t st_now;
        audio_remoteio_get_stats(&st_now);
        if (st_now.running_clients == 0u && sink_async.sessions_done >= 1u) break;
        sleep_ms(5);
    }
    CHECK_EQ_U(sink_async.sessions_done, 1u);
    CHECK(sink_async.sessions[0].frames_received >= 1024u);
    {
        union {
            rio_mig_client_req_t req;
            mig_reply_error_t    rep;
            uint8_t              raw[128];
        } mt;
        memset(&mt, 0, sizeof(mt));
        mt.req.head.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE);
        mt.req.head.msgh_size = (mach_msg_size_t)sizeof(mt.req);
        mt.req.head.msgh_id = RIO_CB_TERMINATE_IO_THREAD;
        mt.req.ndr.int_rep = 1u;
        mt.req.client_id = cli.opaque_ref;
        CHECK_EQ_I(mig_rpc(io_async.io_port, &mt, (uint32_t)sizeof(mt.req), sizeof(mt)),
                   MACH_MSG_SUCCESS);
        pthread_join(io_async.tid, NULL);
        CHECK_EQ_I(ipc_port_destroy(ipc_task_self(), io_async.io_port), KERN_SUCCESS);
    }
    sink_stop(&sink_async);

    sim_uninitialize(&cli);
    sim_close(&cli);
}

static void test_layout_selection(mach_port_name_t srv) {
    static const struct {
        uint32_t channels, enable_flags;
        int expect_stereo;
    } cases[] = {
        {2u, 3u, 1}, /* duplex: only the output slot is populated */
        {2u, 1u, 0}, /* input-only */
        {1u, 2u, 0}, /* mono output */
        {6u, 2u, 0}, /* multichannel output */
    };
    sim_client_t cli;
    sim_open(&cli, srv, 0x444u);
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        rio_asbd_t asbd = make_asbd(48000u, cases[i].channels, 1, 0);
        sim_initialize(&cli, &asbd, cases[i].enable_flags, cases[i].expect_stereo);
        CHECK_EQ_U(cli.hw_out_asbd.mChannelsPerFrame, cases[i].channels);
        sim_uninitialize(&cli);
    }
    sim_close(&cli);
}

static void test_transient_route_change_and_deadline(mach_port_name_t srv, const char *sock_path) {
    /* 1. Transient route change (AUDIO_ERR_DISCONNECTED while socket stays alive):
     *    pump must keep session alive and continue pushing frames after recovery. */
    sink_server_t *sink = calloc(1, sizeof(*sink));
    CHECK(sink != NULL);
    if (!sink) return;
    CHECK_EQ_I(sink_start(sink, sock_path, 0, 512u, 2u), 0);
    sink->inject_route_disconnect_at = 1024u;

    sim_client_t cli;
    sim_open(&cli, srv, 0x555u);
    rio_asbd_t asbd = make_asbd(48000u, 2u, 1, 0);
    sim_initialize(&cli, &asbd, 2u, 1);

    sim_iothread_t io;
    CHECK_EQ_I(sim_start(&cli, &io, 440.0, 440.0, 0.25, 0), 0);
    wait_frames(&io, 4096u);
    audio_remoteio_stats_t mid;
    audio_remoteio_get_stats(&mid);
    CHECK_EQ_U(mid.running_clients, 1u);
    sim_stop(&cli, &io);

    for (int w = 0; w < 100 && sink->sessions_done < 1u; w++) sleep_ms(5);
    CHECK_EQ_U(sink->sessions_done, 1u);
    CHECK(sink->sessions[0].frames_received >= 4096u);
    CHECK_EQ_U(sink->sessions[0].saw_drain, 1u);
    CHECK_EQ_U(sink->sessions[0].saw_close, 1u);

    /* 2. Stalled IOThread: pump must hit absolute reply deadline and clear `running`
     *    on exit even before StopIO is called. */
    sink->inject_route_disconnect_at = 0u;
    sim_iothread_t io_stall;
    memset(&io_stall, 0, sizeof(io_stall));
    CHECK_EQ_I(ipc_port_allocate(ipc_task_self(), MACH_PORT_RIGHT_RECEIVE, &io_stall.io_port),
               KERN_SUCCESS);
    CHECK_EQ_I(ipc_port_insert_right(ipc_task_self(), io_stall.io_port, io_stall.io_port,
                                     MACH_MSG_TYPE_MAKE_SEND), KERN_SUCCESS);
    io_stall.expected_opaque_ref = cli.opaque_ref;
    io_stall.hw_asbd = cli.hw_out_asbd;
    io_stall.shm = (void *)cli.shm_addr;
    io_stall.plane_stride = cli.plane_stride;
    io_stall.freq_l = 440.0;
    io_stall.freq_r = 440.0;
    io_stall.amp = 0.25;
    io_stall.stall_on_second_cb = 1;
    CHECK_EQ_I(pthread_create(&io_stall.tid, NULL, sim_iothread_entry, &io_stall), 0);

    union {
        rio_mig_start_req_t req;
        rio_mig_start_rep_t rep;
        uint8_t             raw[128];
    } m8;
    memset(&m8, 0, sizeof(m8));
    m8.req.base.header.msgh_bits =
        MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE) |
        MACH_MSGH_BITS_COMPLEX;
    m8.req.base.header.msgh_size = (mach_msg_size_t)sizeof(m8.req);
    m8.req.base.header.msgh_id = RIO_MIG_START_IO;
    m8.req.base.body.msgh_descriptor_count = 1u;
    m8.req.io_port.name = io_stall.io_port;
    m8.req.io_port.disposition = MACH_MSG_TYPE_COPY_SEND;
    m8.req.io_port.type = MACH_MSG_PORT_DESCRIPTOR;
    m8.req.ndr.int_rep = 1u;
    m8.req.client_id = cli.client_id;
    CHECK_EQ_I(mig_rpc(cli.server_port, &m8, (uint32_t)sizeof(m8.req), sizeof(m8)),
               MACH_MSG_SUCCESS);
    CHECK_EQ_I(m8.rep.out_status, 0);

    /* Wait for pump to hit RIO_IO_REPLY_DEADLINE_MS (2000 ms) and clear running=0 */
    audio_remoteio_stats_t st_after;
    for (int w = 0; w < 700; w++) {
        audio_remoteio_get_stats(&st_after);
        if (__atomic_load_n(&io_stall.callbacks, __ATOMIC_ACQUIRE) >= 2u &&
            st_after.running_clients == 0u) {
            break;
        }
        sleep_ms(5);
    }
    CHECK(__atomic_load_n(&io_stall.callbacks, __ATOMIC_ACQUIRE) >= 2u);
    CHECK_EQ_U(st_after.running_clients, 0u);

    sim_stop(&cli, &io_stall);
    sim_uninitialize(&cli);
    sim_close(&cli);
    sink_stop(sink);
    free(sink);
}

static void test_duplex_and_format_switches(mach_port_name_t srv, const char *sock_path) {
    /* 1. Full-duplex (enable_flags = 3): stereo F32LE output + stereo F32LE input
     *    (32 KiB in_shm > 16 KiB single page!). Verifies input silence delivery
     *    and simultaneous output sine rendering without wedging. */
    sink_server_t *sink = calloc(1, sizeof(*sink));
    CHECK(sink != NULL);
    if (!sink) return;
    CHECK_EQ_I(sink_start(sink, sock_path, 0, 512u, 3u), 0);

    sim_client_t cli;
    sim_open(&cli, srv, 0x666u);
    rio_asbd_t duplex_asbd = make_asbd(48000u, 2u, 1, 0);
    sim_initialize(&cli, &duplex_asbd, 3u, 1);
    CHECK_EQ_U(cli.in_shm_size, 0x8000u);

    sim_iothread_t io;
    CHECK_EQ_I(sim_start(&cli, &io, 440.0, 880.0, 0.25, 0), 0);
    wait_frames(&io, 4096u);
    sim_stop(&cli, &io);

    CHECK(__atomic_load_n(&io.in_frames_seen, __ATOMIC_ACQUIRE) >= 4096u);
    CHECK_EQ_U(__atomic_load_n(&io.in_nonzero_errors, __ATOMIC_ACQUIRE), 0u);
    for (int w = 0; w < 100 && sink->sessions_done < 1u; w++) sleep_ms(5);
    CHECK_EQ_U(sink->sessions_done, 1u);
    verify_sine_channel(&sink->sessions[0], 0u, 440.0, 0.25);
    verify_sine_channel(&sink->sessions[0], 1u, 880.0, 0.25);

    /* 2. Sample-rate switch (48 kHz -> 44.1 kHz) & channel-count switch (2 ch -> 1 ch)
     *    on the SAME client without leaking audio_helper sessions. */
    sim_uninitialize(&cli);
    rio_asbd_t mono44 = make_asbd(44100u, 1u, 0, 0);
    sim_initialize(&cli, &mono44, 2u, 0);
    CHECK_EQ_U((uint32_t)cli.hw_out_asbd.mSampleRate, 44100u);
    CHECK_EQ_U(cli.hw_out_asbd.mChannelsPerFrame, 1u);

    sim_iothread_t io_mono;
    CHECK_EQ_I(sim_start(&cli, &io_mono, 440.0, 440.0, 0.25, 0), 0);
    wait_frames(&io_mono, 4096u);
    sim_stop(&cli, &io_mono);

    for (int w = 0; w < 100 && sink->sessions_done < 2u; w++) sleep_ms(5);
    CHECK_EQ_U(sink->sessions_done, 2u);
    CHECK_EQ_U(sink->sessions[1].sample_rate, 44100u);
    CHECK_EQ_U(sink->sessions[1].channels, 1u);
    CHECK_EQ_U(sink->sessions[1].saw_drain, 1u);
    CHECK_EQ_U(sink->sessions[1].saw_close, 1u);
    verify_sine_channel(&sink->sessions[1], 0u, 440.0, 0.25);

    /* Switch back to 48 kHz stereo on the same client. */
    sim_uninitialize(&cli);
    sim_initialize(&cli, &duplex_asbd, 2u, 1);
    sim_iothread_t io_48;
    CHECK_EQ_I(sim_start(&cli, &io_48, 440.0, 440.0, 0.25, 0), 0);
    wait_frames(&io_48, 2048u);
    sim_stop(&cli, &io_48);
    for (int w = 0; w < 100 && sink->sessions_done < 3u; w++) sleep_ms(5);
    CHECK_EQ_U(sink->sessions_done, 3u);
    CHECK_EQ_U(sink->sessions[2].sample_rate, 48000u);
    CHECK_EQ_U(sink->sessions[2].channels, 2u);
    CHECK_EQ_U(sink->sessions[2].saw_close, 1u);

    sim_uninitialize(&cli);
    sink_stop(sink);
    free(sink);

    /* 3. Input-only (enable_flags = 1): works cleanly even when helper socket
     *    is absent, delivering zeroed silence frames with out_frames == 0. */
    unlink(sock_path);
    rio_asbd_t in_only = make_asbd(48000u, 1u, 0, 0);
    sim_initialize(&cli, &in_only, 1u, 0);
    sim_iothread_t io_in;
    CHECK_EQ_I(sim_start(&cli, &io_in, 0.0, 0.0, 0.0, 0), 0);
    for (int i = 0; i < 200; i++) {
        if (__atomic_load_n(&io_in.in_frames_seen, __ATOMIC_ACQUIRE) >= 2048u) break;
        sleep_ms(5);
    }
    sim_stop(&cli, &io_in);
    CHECK(__atomic_load_n(&io_in.in_frames_seen, __ATOMIC_ACQUIRE) >= 2048u);
    CHECK_EQ_U(__atomic_load_n(&io_in.in_nonzero_errors, __ATOMIC_ACQUIRE), 0u);
    CHECK_EQ_U(__atomic_load_n(&io_in.frames_rendered, __ATOMIC_ACQUIRE), 0u);
    CHECK_EQ_U(__atomic_load_n(&io_in.last_out_lead_ticks, __ATOMIC_ACQUIRE), 0u);

    sim_uninitialize(&cli);
    sim_close(&cli);
}

static void test_output_latency_compensation(mach_port_name_t srv, const char *sock_path) {
    /* 1. 1:1 timebase (ns): verify READY baseline latency (~53.3 ms for buf=2048,
     *    burst=512 at 48 kHz), dynamic upward convergence when AAudio FIFO backlog
     *    grows to 90 ms (4320 frames), and monotonic downward convergence when it
     *    drops to 20 ms (960 frames). */
    __atomic_store_n(&g_tb_numer, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_tb_denom, 1u, __ATOMIC_RELEASE);
    g_env_audio_latency_ms = NULL;

    sink_server_t *sink = calloc(1, sizeof(*sink));
    CHECK(sink != NULL);
    if (!sink) return;
    CHECK_EQ_I(sink_start(sink, sock_path, 0, 512u, 3u), 0);
    __atomic_store_n(&sink->hw_lag_frames, 4320u, __ATOMIC_RELEASE); /* 90 ms @ 48 kHz */

    sim_client_t cli;
    sim_open(&cli, srv, 0x777u);
    rio_asbd_t asbd = make_asbd(48000u, 2u, 1, 0);
    sim_initialize(&cli, &asbd, 2u, 1);

    sim_iothread_t io;
    CHECK_EQ_I(sim_start(&cli, &io, 440.0, 440.0, 0.25, 0), 0);
    /* Wait for ~10 ACK cycles (~40 bursts = 20480 frames, ~427 ms) to converge to ~100.7 ms. */
    wait_frames(&io, 20480u);
    uint64_t first_ns = __atomic_load_n(&io.first_out_lead_ticks, __ATOMIC_ACQUIRE);
    uint64_t high_ns = __atomic_load_n(&io.last_out_lead_ticks, __ATOMIC_ACQUIRE);
    /* Initial baseline = (2048 + 512) / 48000 = 53.33 ms */
    CHECK(first_ns >= 52000000ULL && first_ns <= 55000000ULL);
    /* Converged high lag = (4320 + 512) / 48000 = 100.67 ms */
    CHECK(high_ns >= 92000000ULL && high_ns <= 103000000ULL);
    CHECK(high_ns > first_ns + 30000000ULL);

    /* Drop AAudio backlog to 20 ms (960 frames -> target 30.67 ms); out_ts must stay monotonic! */
    __atomic_store_n(&sink->hw_lag_frames, 960u, __ATOMIC_RELEASE);
    uint32_t cur_frames = __atomic_load_n(&io.frames_rendered, __ATOMIC_ACQUIRE);
    wait_frames(&io, cur_frames + 20480u);
    uint64_t low_ns = __atomic_load_n(&io.last_out_lead_ticks, __ATOMIC_ACQUIRE);
    CHECK(low_ns >= 28000000ULL && low_ns <= 42000000ULL);
    CHECK(low_ns + 40000000ULL < high_ns);
    CHECK_EQ_U(__atomic_load_n(&io.out_host_monotonic_errors, __ATOMIC_ACQUIRE), 0u);
    sim_stop(&cli, &io);
    for (int w = 0; w < 100 && sink->sessions_done < 1u; w++) sleep_ms(5);
    CHECK_EQ_U(sink->sessions_done, 1u);

    /* 2. Real arm64 zeus 19.2 MHz Mach timebase (1e9 / 19.2e6 = 625 / 12):
     *    burst=192, buf=1536 (32 ms), hal=480 (10 ms) -> 42.0 ms = 806,400 ticks! */
    sink->burst_frames = 192u;
    sink->buffer_size_frames = 1536u;
    __atomic_store_n(&sink->hw_lag_frames, 1536u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_tb_numer, 625u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_tb_denom, 12u, __ATOMIC_RELEASE);

    sim_iothread_t io_tb;
    CHECK_EQ_I(sim_start(&cli, &io_tb, 440.0, 440.0, 0.25, 0), 0);
    wait_frames(&io_tb, 1920u);
    uint64_t lead_ticks = __atomic_load_n(&io_tb.last_out_lead_ticks, __ATOMIC_ACQUIRE);
    /* 42 ms @ 19.2 MHz = 806,400 ticks (NOT 42,000,000 raw ns!). */
    CHECK(lead_ticks >= 790000ULL && lead_ticks <= 820000ULL);
    CHECK_EQ_U(__atomic_load_n(&io_tb.out_host_monotonic_errors, __ATOMIC_ACQUIRE), 0u);
    sim_stop(&cli, &io_tb);

    /* 3. Explicit IOSWINE_AUDIO_LATENCY_MS=75 override under 19.2 MHz timebase:
     *    75 ms @ 19.2 MHz = 1,440,000 ticks. */
    g_env_audio_latency_ms = "75";
    sim_iothread_t io_ov;
    CHECK_EQ_I(sim_start(&cli, &io_ov, 440.0, 440.0, 0.25, 0), 0);
    wait_frames(&io_ov, 960u);
    uint64_t ov_ticks = __atomic_load_n(&io_ov.last_out_lead_ticks, __ATOMIC_ACQUIRE);
    CHECK(ov_ticks >= 1439000ULL && ov_ticks <= 1441000ULL);
    CHECK_EQ_U(__atomic_load_n(&io_ov.out_host_monotonic_errors, __ATOMIC_ACQUIRE), 0u);
    sim_stop(&cli, &io_ov);

    g_env_audio_latency_ms = NULL;
    __atomic_store_n(&g_tb_numer, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_tb_denom, 1u, __ATOMIC_RELEASE);

    for (int w = 0; w < 100 && sink->sessions_done < 3u; w++) sleep_ms(5);
    CHECK_EQ_U(sink->sessions_done, 3u);
    sim_uninitialize(&cli);
    sim_close(&cli);
    sink_stop(sink);
    free(sink);
}

int main(void) {
    char sock_path[96];
    snprintf(sock_path, sizeof(sock_path), "/tmp/opencode/rio-test-%d.sock", (int)getpid());
    signal(SIGPIPE, SIG_IGN);
    ipc_init();

    int fds_before = count_open_fds();
    unsigned threads_before = count_threads();

    /* 1. Gating, bootstrap registration, handshake, missing-helper negative check */
    test_gating_and_bootstrap(sock_path);

    /* 1b. Regression invariant: 23G90 AURemoteIO::Initialize + AUBase::ReallocateBuffers
     * allocate 4096-frame stereo F32 buffers (32 KiB = 0x8000, aligned 0x8000), which hit
     * libsystem_platform's >= 0x8000 __platform_bzero DC ZVA path (patched by loader/lsk.c
     * whenever DCZID_EL0 != 64 B, e.g. QEMU -cpu max BS=7 = 512 B). */
    {
        rio_asbd_t a48 = make_asbd(48000u, 2u, 1, 0);
        uint32_t stride = 0u, nplanes = 0u;
        size_t aligned = 0u;
        uint32_t total = audio_remoteio_shm_layout(&a48, &stride, &nplanes, &aligned);
        CHECK_EQ_U(total, 0x8000u);
        CHECK_EQ_U(stride, 0x8000u);
        CHECK_EQ_U(nplanes, 1u);
        CHECK_EQ_U(aligned, 0x8000u);
    }

    int64_t err = 0;
    mach_port_name_t srv = bootstrap_lookup(AUDIO_REMOTEIO_SERVICE_NAME, &err);
    CHECK_EQ_I(err, 0);
    CHECK(srv != MACH_PORT_NULL);

    /* 2. 48 kHz stereo F32LE interleaved over SOCK_SEQPACKET + clean restart! */
    test_format_burst(srv, sock_path, 0, 48000u, 1, 0, 440.0, 440.0, 512u, 4096u, 1);

    /* 3. 48 kHz stereo F32LE non-interleaved (planar) L=440 Hz, R=880 Hz */
    test_format_burst(srv, sock_path, 0, 48000u, 1, 1, 440.0, 880.0, 512u, 4096u, 0);

    /* 4. 44.1 kHz stereo S16LE interleaved over SOCK_STREAM (AUTO fallback!) */
    test_format_burst(srv, sock_path, 1, 44100u, 0, 0, 440.0, 440.0, 512u, 4096u, 0);

    /* 5. 48 kHz stereo S16LE non-interleaved (planar) L=440 Hz, R=880 Hz */
    test_format_burst(srv, sock_path, 0, 48000u, 0, 1, 440.0, 880.0, 512u, 4096u, 0);

    /* 6. Silence flag, exotic ASBD fallback, Get/SetProperty, unknown MIG ID */
    test_silence_and_misc_migs(srv, sock_path);
    test_layout_selection(srv);
    /* 7. Transient Android route change survival + stalled IOThread deadline */
    test_transient_route_change_and_deadline(srv, sock_path);
    /* 8. Full-duplex bus 1 silence, input-only, sample-rate & channel switches */
    test_duplex_and_format_switches(srv, sock_path);
    /* 9. AAudio output latency timestamp compensation (092 A/V sync) */
    test_output_latency_compensation(srv, sock_path);

    audio_remoteio_stats_t stats;
    audio_remoteio_get_stats(&stats);
    CHECK_EQ_U(stats.opens, 10u);
    CHECK_EQ_U(stats.closes, 10u);
    CHECK_EQ_U(stats.inits, 16u);
    CHECK_EQ_U(stats.uninits, 16u);
    CHECK_EQ_U(stats.starts, 16u);
    CHECK_EQ_U(stats.stops, 16u);
    CHECK_EQ_U(stats.active_clients, 0u);
    CHECK_EQ_U(stats.running_clients, 0u);
    CHECK(stats.frames_pushed >= 37888u);
    CHECK(stats.silence_frames >= 2048u);
    CHECK(stats.bridge_errors >= 2u); /* missing-helper control + transient route disconnect */

    CHECK_EQ_I(ipc_port_deallocate(ipc_task_self(), srv), KERN_SUCCESS);
    audio_remoteio_shutdown();

    /* After shutdown, listener thread is joined (wait briefly for /proc/self/task reap). */
    for (int i = 0; i < 200 && count_threads() != threads_before; i++) sleep_ms(5);
    CHECK_EQ_U(count_threads(), threads_before);
    CHECK_EQ_U(bootstrap_lookup(AUDIO_REMOTEIO_SERVICE_NAME, &err), MACH_PORT_NULL);
    CHECK_EQ_I(err, 124);

    int fds_after = count_open_fds();
    CHECK_EQ_I(fds_after, fds_before);

    if (g_failures == 0) {
        printf("audio_remoteio_test: PASS (%d checks, frames=%llu, callbacks=%llu, xruns=0, fds=%d->%d)\n",
               g_checks, (unsigned long long)stats.frames_pushed,
               (unsigned long long)stats.callbacks, fds_before, fds_after);
        return 0;
    }
    fprintf(stderr, "audio_remoteio_test: FAIL (%d/%d checks failed)\n", g_failures, g_checks);
    return 1;
}
