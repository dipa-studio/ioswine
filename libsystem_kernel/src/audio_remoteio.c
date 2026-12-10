/*
 * audio_remoteio.c - In-process com.apple.audio.AURemoteIOServer MIG bridge.
 *
 * Implements the verified 23G90 libEmbeddedSystemAUs.dylib AURemoteIO server
 * protocol (MIG 88000..88015, callback 89000 _XPerformIO, shared memory via
 * PORT_KOBJECT_MEM_ENTRY + vm_map) and bridges rendered PCM frames onto our
 * existing freestanding ISWA v1 audio_bridge transport.
 *
 * Compiles both as a freestanding arm64e libsystem_kernel.dylib object
 * (raw Linux syscalls via linux.h, zero malloc/libc) and as a Linux host
 * test object (tests/host/audio_remoteio_test.c, plain + ASan/UBSan).
 */
#if !defined(__APPLE__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "audio_remoteio.h"
#include "audio_bridge.h"
#include "launchd.h"
#include "svchost.h"
#include "xpcwire.h"
#include "linux.h"

#if !defined(__APPLE__)
#include <pthread.h>
#endif

extern int g_ipc_trace;
extern int mach_vm_deallocate(uint32_t target, uint64_t address, uint64_t size)
    __asm__("_mach_vm_deallocate");

typedef struct {
    uint32_t numer;
    uint32_t denom;
} rio_mach_timebase_t;

extern uint64_t rio_mach_absolute_time(void) __asm__("_mach_absolute_time");
extern int rio_mach_timebase_info(rio_mach_timebase_t *info) __asm__("_mach_timebase_info");

/* ------------------------------------------------------------------ */
/* Configuration & constants                                          */
/* ------------------------------------------------------------------ */

#define RIO_MAX_CLIENTS            8u
#define RIO_SOCK_PATH_MAX          108u
#define RIO_GUEST_PAGE_SIZE        16384u
#define RIO_GUEST_PAGE_MASK        (RIO_GUEST_PAGE_SIZE - 1u)
#define RIO_LINUX_F_DUPFD_CLOEXEC  1030
#define RIO_LINUX_MFD_CLOEXEC      1
#define RIO_LINUX_CLOCK_MONOTONIC  1
#define RIO_IO_REPLY_TIMEOUT_MS    200u
#define RIO_IO_REPLY_DEADLINE_MS   2000u
#define RIO_BRIDGE_IO_TIMEOUT_MS   500
#define RIO_BRIDGE_DRAIN_MS        400
#define RIO_MAX_INTERLEAVE_BYTES   (RIO_MAX_BURST_FRAMES * AUDIO_MAX_CHANNELS * 4u)
#define RIO_THREAD_STACK_BYTES     32768u
#define RIO_LATENCY_MAX_NS         500000000ULL /* 500 ms output latency ceiling */
#define RIO_LATENCY_ACK_PERIOD     4u           /* sample live AAudio queue depth every 4 bursts */

/* ------------------------------------------------------------------ */
/* Freestanding byte / string / logging helpers                       */
/* ------------------------------------------------------------------ */

static void rio_memcpy(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0; i < n; i++) d[i] = s[i];
}

static void rio_memset(void *dst, uint8_t v, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    for (size_t i = 0; i < n; i++) d[i] = v;
}

static size_t rio_strlen(const char *s) {
    size_t n = 0;
    if (!s) return 0;
    while (s[n] != '\0') n++;
    return n;
}

static void rio_strlcpy(char *dst, const char *src, size_t cap) {
    size_t i = 0;
    if (!dst || cap == 0u) return;
    if (src) {
        while (i + 1u < cap && src[i] != '\0') {
            dst[i] = src[i];
            i++;
        }
    }
    dst[i] = '\0';
}

static void rio_log_str(const char *s) {
    if (!g_ipc_trace || !s) return;
    (void)sys_write(2, s, rio_strlen(s));
}

static void rio_log_u64(uint64_t v) {
    char buf[24];
    int idx = 23;
    if (!g_ipc_trace) return;
    buf[idx] = '\0';
    if (v == 0u) {
        buf[--idx] = '0';
    } else {
        while (v > 0u && idx > 0) {
            buf[--idx] = (char)('0' + (v % 10u));
            v /= 10u;
        }
    }
    (void)sys_write(2, &buf[idx], (size_t)(23 - idx));
}

/* ------------------------------------------------------------------ */
/* Monotonic clock & futex helpers                                    */
/* ------------------------------------------------------------------ */

typedef struct {
    int64_t tv_sec;
    int64_t tv_nsec;
} rio_timespec_t;

static uint64_t rio_now_ns(void) {
    rio_timespec_t ts = { 0, 0 };
    if (sys2(SYS_clock_gettime, RIO_LINUX_CLOCK_MONOTONIC, &ts) != 0) return 0u;
    if (ts.tv_sec < 0) return 0u;
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static uint32_t rio_gcd_u32(uint32_t a, uint32_t b) {
    while (b != 0u) {
        uint32_t t = a % b;
        a = b;
        b = t;
    }
    return a ? a : 1u;
}

static void rio_get_timebase(uint32_t *numer_out, uint32_t *denom_out) {
    rio_mach_timebase_t tb = { 1u, 1u };
    if (rio_mach_timebase_info(&tb) == 0 && tb.numer != 0u && tb.denom != 0u) {
        uint32_t g = rio_gcd_u32(tb.numer, tb.denom);
        *numer_out = tb.numer / g;
        *denom_out = tb.denom / g;
    } else {
        *numer_out = 1u;
        *denom_out = 1u;
    }
}

/* Convert nanoseconds into Mach absolute time ticks: ticks = ns * denom / numer.
 * Split 64-bit math avoids __udivti3 in freestanding arm64e builds. */
static uint64_t rio_ns_to_mach_ticks(uint64_t ns, uint32_t numer, uint32_t denom) {
    if (numer == 0u || denom == 0u || numer == denom) return ns;
    uint64_t q = ns / (uint64_t)numer;
    uint64_t r = ns % (uint64_t)numer;
    uint64_t rem_ticks;
    if (r <= UINT64_MAX / (uint64_t)denom) {
        rem_ticks = (r * (uint64_t)denom) / (uint64_t)numer;
    } else {
        rem_ticks = ((r >> 16) * (uint64_t)denom) / (((uint64_t)numer >> 16) | 1ULL);
    }
    return q * (uint64_t)denom + rem_ticks;
}

static uint32_t rio_compute_hal_frames(uint32_t rate, uint32_t burst,
                                       uint32_t perf_mode, uint32_t sharing_mode) {
    uint32_t min_f, f;
    if (rate == 0u) return burst;
    if (perf_mode == AUDIO_PERF_LOW_LATENCY && sharing_mode == AUDIO_SHARING_EXCLUSIVE) {
        min_f = rate / 200u; /* 5 ms floor */
        f = burst > min_f ? burst : min_f;
    } else if (perf_mode == AUDIO_PERF_LOW_LATENCY) {
        min_f = rate / 100u; /* 10 ms floor (Android FastMixer + HAL) */
        f = burst > min_f ? burst : min_f;
    } else {
        min_f = rate / 50u;  /* 20 ms floor (normal AudioFlinger mixer) */
        f = (burst * 2u) > min_f ? (burst * 2u) : min_f;
    }
    return f;
}

static uint64_t rio_frames_to_ns(uint64_t frames, uint32_t rate) {
    uint64_t ns;
    if (rate == 0u || frames == 0u) return 0u;
    if (frames > (uint64_t)rate) frames = (uint64_t)rate;
    ns = (frames * 1000000000ULL) / (uint64_t)rate;
    if (ns > RIO_LATENCY_MAX_NS) ns = RIO_LATENCY_MAX_NS;
    return ns;
}

static uint64_t rio_parse_latency_override_ns(int *has_override) {
    const char *s = lsk_getenv("IOSWINE_AUDIO_LATENCY_MS");
    uint64_t ms = 0u;
    *has_override = 0;
    if (!s || s[0] == '\0') return 0u;
    for (size_t i = 0; s[i] != '\0'; i++) {
        if (s[i] < '0' || s[i] > '9') return 0u;
        ms = ms * 10u + (uint64_t)(s[i] - '0');
        if (ms > 500u) ms = 500u;
    }
    *has_override = 1;
    return ms * 1000000ULL;
}

static void rio_futex_wait_ns(uint32_t *addr, uint32_t expected, uint64_t timeout_ns) {
    rio_timespec_t ts;
    rio_timespec_t *tsp = NULL;
    if (timeout_ns > 0u) {
        ts.tv_sec = (int64_t)(timeout_ns / 1000000000ULL);
        ts.tv_nsec = (int64_t)(timeout_ns % 1000000000ULL);
        tsp = &ts;
    }
    (void)sys4(SYS_futex, (long)addr, FUTEX_WAIT_PRIVATE, (long)expected, (long)tsp);
}

static void rio_futex_wake_all(uint32_t *addr) {
    (void)sys3(SYS_futex, (long)addr, FUTEX_WAKE_PRIVATE, 0x7fffffff);
}

static void rio_lock_acquire(uint32_t *lock) {
    while (__atomic_exchange_n(lock, 1u, __ATOMIC_ACQUIRE) != 0u) {
        rio_futex_wait_ns(lock, 1u, 0u);
    }
}

static void rio_lock_release(uint32_t *lock) {
    __atomic_store_n(lock, 0u, __ATOMIC_RELEASE);
    (void)sys3(SYS_futex, (long)lock, FUTEX_WAKE_PRIVATE, 1);
}

/* ------------------------------------------------------------------ */
/* Server & per-client state (static BSS, zero malloc)                */
/* ------------------------------------------------------------------ */

typedef struct {
    uint32_t         in_use;
    uint32_t         slot;
    uint32_t         client_id;
    uint32_t         opaque_ref;
    uint32_t         personality;
    uint32_t         session_id;
    mach_port_name_t event_port;

    /* Initialized format & shared output/input memory (mapped RW in server) */
    uint32_t         initialized;
    uint32_t         enable_flags;
    rio_asbd_t       out_asbd;
    rio_asbd_t       in_asbd;
    uint32_t         out_rate;
    uint32_t         out_channels;
    uint32_t         out_format;          /* AUDIO_FMT_PCM_S16LE or _F32LE */
    uint32_t         out_non_interleaved; /* 1 if planar */
    uint32_t         out_plane_stride;    /* 16-byte aligned bytes per plane */
    uint32_t         out_num_planes;
    void            *out_shm;
    size_t           out_shm_size;
    uint32_t         in_rate;
    uint32_t         in_channels;
    uint32_t         in_format;           /* AUDIO_FMT_PCM_S16LE or _F32LE */
    uint32_t         in_non_interleaved;  /* 1 if planar */
    uint32_t         in_plane_stride;     /* 16-byte aligned bytes per plane */
    uint32_t         in_num_planes;
    void            *in_shm;
    size_t           in_shm_size;

    /* Active IO / render pump state */
    mach_port_name_t io_port;
    mach_port_name_t io_reply_port;
    uint32_t         running;             /* futex-waited by pump for pacing/stop */
    uint32_t         pump_started;
    uint32_t         burst_frames;
    uint32_t         out_latency_ready_frames; /* AAudio FIFO size reported in READY */
    uint32_t         out_latency_hal_frames;   /* estimated AudioFlinger/HAL output latency */
    uint64_t         out_latency_ns;           /* smoothed AAudio output latency (ns) */
    uint64_t         last_out_host_time;       /* monotonic floor for out_ts.mHostTime */
    int64_t          sample_time;
    audio_bridge_t   bridge;
    uint8_t          scratch_buf[RIO_MAX_INTERLEAVE_BYTES];
#if !defined(__APPLE__)
    pthread_t        pump_thread;
#else
    int32_t          pump_tid;            /* kernel-cleared via CLONE_CHILD_CLEARTID */
#endif
} rio_client_t;

typedef struct {
    uint32_t               lock;
    uint32_t               started;
    uint32_t               shutting_down;
    uint32_t               next_client_id;
    mach_port_name_t       service_port;
    char                   sock_path[RIO_SOCK_PATH_MAX];
    rio_client_t           clients[RIO_MAX_CLIENTS];
    audio_remoteio_stats_t stats;
#if !defined(__APPLE__)
    pthread_t              listener_thread;
#else
    int32_t                listener_tid;
#endif
} rio_server_t;

static rio_server_t g_rio;

static void rio_stat_inc(uint64_t *field, uint64_t delta) {
    (void)__atomic_add_fetch(field, delta, __ATOMIC_RELAXED);
}

/* ------------------------------------------------------------------ */
/* Format negotiation & SharedAudioBuffer layout                      */
/* ------------------------------------------------------------------ */

static void rio_canonical_asbd(rio_asbd_t *out) {
    rio_memset(out, 0, sizeof(*out));
    out->mSampleRate = 48000.0;
    out->mFormatID = RIO_FORMAT_LINEAR_PCM;
    out->mFormatFlags = RIO_LPCM_FLAG_IS_FLOAT | RIO_LPCM_FLAG_IS_PACKED;
    out->mBytesPerPacket = 8u;
    out->mFramesPerPacket = 1u;
    out->mBytesPerFrame = 8u;
    out->mChannelsPerFrame = 2u;
    out->mBitsPerChannel = 32u;
    out->mReserved = 0u;
}

/* Validate whether a client-requested output ASBD can be served natively
 * without an AudioConverter; if not, fall back to canonical 48 kHz stereo
 * F32LE interleaved so Apple's AURemoteIO creates its in-process converter. */
static void rio_negotiate_output_asbd(const rio_asbd_t *req,
                                      rio_asbd_t *hw_out,
                                      uint32_t *rate_out,
                                      uint32_t *ch_out,
                                      uint32_t *fmt_out,
                                      uint32_t *non_interleaved_out) {
    uint32_t rate = 0u;
    uint32_t ch = req->mChannelsPerFrame;
    uint32_t flags = req->mFormatFlags;
    uint32_t non_interleaved = (flags & RIO_LPCM_FLAG_NON_INTERLEAVED) ? 1u : 0u;
    uint32_t fmt = 0u;
    uint32_t bps = 0u;
    int valid = 0;

    if (req->mSampleRate >= (double)AUDIO_MIN_SAMPLE_RATE &&
        req->mSampleRate <= (double)AUDIO_MAX_SAMPLE_RATE) {
        rate = (uint32_t)(req->mSampleRate + 0.5);
    }

    if (req->mFormatID == RIO_FORMAT_LINEAR_PCM &&
        rate >= AUDIO_MIN_SAMPLE_RATE && rate <= AUDIO_MAX_SAMPLE_RATE &&
        ch >= AUDIO_MIN_CHANNELS && ch <= AUDIO_MAX_CHANNELS &&
        req->mFramesPerPacket == 1u &&
        (flags & RIO_LPCM_FLAG_IS_BIG_ENDIAN) == 0u) {
        if ((flags & RIO_LPCM_FLAG_IS_FLOAT) != 0u && req->mBitsPerChannel == 32u) {
            fmt = AUDIO_FMT_PCM_F32LE;
            bps = 4u;
        } else if ((flags & RIO_LPCM_FLAG_IS_FLOAT) == 0u &&
                   (flags & RIO_LPCM_FLAG_IS_SIGNED_INT) != 0u &&
                   req->mBitsPerChannel == 16u) {
            fmt = AUDIO_FMT_PCM_S16LE;
            bps = 2u;
        }
        if (bps != 0u) {
            uint32_t expect_bpf = non_interleaved ? bps : (bps * ch);
            if (req->mBytesPerFrame == expect_bpf &&
                req->mBytesPerPacket == expect_bpf) {
                valid = 1;
            }
        }
    }

    if (valid) {
        *hw_out = *req;
        hw_out->mSampleRate = (double)rate;
        hw_out->mReserved = 0u;
        *rate_out = rate;
        *ch_out = ch;
        *fmt_out = fmt;
        *non_interleaved_out = non_interleaved;
    } else {
        rio_canonical_asbd(hw_out);
        *rate_out = 48000u;
        *ch_out = 2u;
        *fmt_out = AUDIO_FMT_PCM_F32LE;
        *non_interleaved_out = 0u;
    }
}

/* Matches 23G90 IPCAUSharedMemoryBase::InitClient(asbd, 1, 4096, token) for
 * SharedAudioBuffer (mHeaderSize == 0). Returns raw byte length (0 on invalid). */
uint32_t audio_remoteio_shm_layout(const rio_asbd_t *asbd,
                                   uint32_t *plane_stride_out,
                                   uint32_t *num_planes_out,
                                   size_t *aligned_bytes_out) {
    uint32_t nplanes;
    uint32_t stride;
    uint64_t total;
    size_t aligned;

    if (!asbd || asbd->mBytesPerFrame == 0u ||
        asbd->mChannelsPerFrame < AUDIO_MIN_CHANNELS ||
        asbd->mChannelsPerFrame > AUDIO_MAX_CHANNELS) {
        return 0u;
    }
    nplanes = (asbd->mFormatFlags & RIO_LPCM_FLAG_NON_INTERLEAVED)
                  ? asbd->mChannelsPerFrame
                  : 1u;
    stride = ((RIO_SHM_MAX_FRAMES * asbd->mBytesPerFrame) + 15u) & ~15u;
    total = (uint64_t)stride * (uint64_t)nplanes;
    if (total == 0u || total > 0x1000000u) return 0u;
    aligned = ((size_t)total + RIO_GUEST_PAGE_MASK) & ~(size_t)RIO_GUEST_PAGE_MASK;

    if (plane_stride_out) *plane_stride_out = stride;
    if (num_planes_out) *num_planes_out = nplanes;
    if (aligned_bytes_out) *aligned_bytes_out = aligned;
    return (uint32_t)total;
}

/* ------------------------------------------------------------------ */
/* Shared memory entry creation (memfd + MAP_SHARED + PORT_KOBJECT)   */
/* ------------------------------------------------------------------ */

static mach_port_name_t rio_create_mem_entry(size_t aligned_bytes,
                                             void **server_map_out) {
    int fd;
    int entry_fd;
    void *mapped = NULL;
    struct ipc_mem_entry entry;
    mach_port_name_t port;

    if (server_map_out) *server_map_out = NULL;
    if (aligned_bytes == 0u || (aligned_bytes & RIO_GUEST_PAGE_MASK) != 0u) {
        return MACH_PORT_NULL;
    }

    fd = (int)sys2(SYS_memfd_create, (long)"ioswine-rio", RIO_LINUX_MFD_CLOEXEC);
    if (fd < 0) return MACH_PORT_NULL;

    if (sys2(SYS_ftruncate, fd, (long)aligned_bytes) < 0) {
        (void)sys1(SYS_close, fd);
        return MACH_PORT_NULL;
    }

    if (server_map_out) {
        mapped = sys_mmap(NULL, aligned_bytes, PROT_READ | PROT_WRITE,
                          MAP_SHARED, fd, 0);
        if ((uintptr_t)mapped >= (uintptr_t)-4095) {
            (void)sys1(SYS_close, fd);
            return MACH_PORT_NULL;
        }
        entry_fd = (int)sys3(SYS_fcntl, fd, RIO_LINUX_F_DUPFD_CLOEXEC, 0);
        (void)sys1(SYS_close, fd);
        if (entry_fd < 0) {
            (void)sys_munmap(mapped, aligned_bytes);
            return MACH_PORT_NULL;
        }
    } else {
        entry_fd = fd;
    }

    entry.fd = entry_fd;
    entry.prot = 3; /* VM_PROT_READ | VM_PROT_WRITE */
    entry.offset = 0u;
    entry.size = (uint64_t)aligned_bytes;

    port = ipc_mem_entry_create(&entry);
    if (port == MACH_PORT_NULL) {
        (void)sys1(SYS_close, entry_fd);
        if (mapped) (void)sys_munmap(mapped, aligned_bytes);
        return MACH_PORT_NULL;
    }
    if (server_map_out) *server_map_out = mapped;
    return port;
}

/* ------------------------------------------------------------------ */
/* Client lookup & teardown helpers                                   */
/* ------------------------------------------------------------------ */

static rio_client_t *rio_find_client(uint32_t client_id) {
    if (client_id == 0u) return NULL;
    for (uint32_t i = 0; i < RIO_MAX_CLIENTS; i++) {
        if (g_rio.clients[i].in_use && g_rio.clients[i].client_id == client_id) {
            return &g_rio.clients[i];
        }
    }
    return NULL;
}

static void rio_unmap_client_shm(rio_client_t *c) {
    if (c->out_shm && c->out_shm_size > 0u) {
        (void)sys_munmap(c->out_shm, c->out_shm_size);
    }
    if (c->in_shm && c->in_shm_size > 0u) {
        (void)sys_munmap(c->in_shm, c->in_shm_size);
    }
    c->out_shm = NULL;
    c->out_shm_size = 0u;
    c->in_shm = NULL;
    c->in_shm_size = 0u;
    c->sample_time = 0;
    c->initialized = 0u;
}

static void rio_stop_client(rio_client_t *c) {
    if (!c) return;
    if (c->pump_started) {
        __atomic_store_n(&c->running, 0u, __ATOMIC_RELEASE);
        rio_futex_wake_all(&c->running);
#if !defined(__APPLE__)
        (void)pthread_join(c->pump_thread, NULL);
#else
        for (;;) {
            int32_t tid = __atomic_load_n(&c->pump_tid, __ATOMIC_ACQUIRE);
            if (tid == 0) break;
            rio_futex_wait_ns((uint32_t *)&c->pump_tid, (uint32_t)tid, 10000000ULL);
        }
#endif
        c->pump_started = 0u;
        rio_stat_inc(&g_rio.stats.stops, 1u);
    } else {
        __atomic_store_n(&c->running, 0u, __ATOMIC_RELEASE);
        if (audio_bridge_is_connected(&c->bridge)) {
            audio_bridge_close(&c->bridge);
        }
    }
    if (c->io_port != MACH_PORT_NULL) {
        (void)ipc_port_deallocate(ipc_task_self(), c->io_port);
        c->io_port = MACH_PORT_NULL;
    }
    if (c->io_reply_port != MACH_PORT_NULL) {
        (void)ipc_port_destroy(ipc_task_self(), c->io_reply_port);
        c->io_reply_port = MACH_PORT_NULL;
    }
}

/* ------------------------------------------------------------------ */
/* Real-time render pump thread (89000 _XPerformIO -> audio_bridge)   */
/* ------------------------------------------------------------------ */

static void rio_pack_timestamp(uint8_t out[32], int64_t sample_time,
                               uint64_t host_time, double rate_scalar,
                               uint32_t flags) {
    uint32_t pad = 0u;
    rio_memcpy(out + 0, &sample_time, 8u);
    rio_memcpy(out + 8, &host_time, 8u);
    rio_memcpy(out + 16, &rate_scalar, 8u);
    rio_memcpy(out + 24, &flags, 4u);
    rio_memcpy(out + 28, &pad, 4u);
}

static void rio_interleave_planes(uint8_t *dst, const uint8_t *shm,
                                  uint32_t plane_stride, uint32_t channels,
                                  uint32_t frames, uint32_t bps) {
    if (bps == 4u) {
        for (uint32_t f = 0u; f < frames; f++) {
            uint8_t *frame_dst = dst + (size_t)f * (size_t)channels * 4u;
            for (uint32_t ch = 0u; ch < channels; ch++) {
                const uint8_t *src = shm + (size_t)ch * (size_t)plane_stride + (size_t)f * 4u;
                rio_memcpy(frame_dst + (size_t)ch * 4u, src, 4u);
            }
        }
    } else {
        for (uint32_t f = 0u; f < frames; f++) {
            uint8_t *frame_dst = dst + (size_t)f * (size_t)channels * 2u;
            for (uint32_t ch = 0u; ch < channels; ch++) {
                const uint8_t *src = shm + (size_t)ch * (size_t)plane_stride + (size_t)f * 2u;
                frame_dst[(size_t)ch * 2u + 0u] = src[0];
                frame_dst[(size_t)ch * 2u + 1u] = src[1];
            }
        }
    }
}

static void rio_zero_input_shm(const rio_client_t *c, uint32_t frames) {
    if (!c->in_shm || frames == 0u) return;
    uint32_t in_bps = audio_bridge_bytes_per_sample(c->in_format);
    if (in_bps == 0u || c->in_channels == 0u) return;
    uint8_t *base = (uint8_t *)c->in_shm;
    if (c->in_non_interleaved) {
        size_t plane_bytes = (size_t)frames * (size_t)in_bps;
        for (uint32_t ch = 0u; ch < c->in_num_planes; ch++) {
            size_t off = (size_t)ch * (size_t)c->in_plane_stride;
            if (off + plane_bytes <= c->in_shm_size) {
                rio_memset(base + off, 0, plane_bytes);
            }
        }
    } else {
        size_t total = (size_t)frames * (size_t)in_bps * (size_t)c->in_channels;
        if (total <= c->in_shm_size) {
            rio_memset(base, 0, total);
        }
    }
}

static void rio_pump_run(rio_client_t *c) {
    int out_enabled = (c->enable_flags & 2u) != 0u;
    int in_enabled = (c->enable_flags & 1u) != 0u;
    uint32_t frames = c->burst_frames;
    uint32_t pace_rate = out_enabled ? c->out_rate : c->in_rate;
    uint32_t bps = audio_bridge_bytes_per_sample(c->out_format);
    uint32_t frame_bytes = bps * c->out_channels;
    uint64_t period_ns;
    uint64_t next_wake_ns;
    uint32_t tb_numer = 1u, tb_denom = 1u;
    uint32_t cb_iter = 0u;
    int has_latency_override = 0;

    if (frames == 0u || frames > RIO_MAX_BURST_FRAMES) frames = RIO_DEFAULT_BURST_FRAMES;
    if (pace_rate < AUDIO_MIN_SAMPLE_RATE || pace_rate > AUDIO_MAX_SAMPLE_RATE) {
        pace_rate = 48000u;
    }
    period_ns = ((uint64_t)frames * 1000000000ULL) / (uint64_t)pace_rate;
    if (period_ns < 1000000ULL) period_ns = 1000000ULL;
    rio_get_timebase(&tb_numer, &tb_denom);
    if (out_enabled) {
        uint64_t override_ns = rio_parse_latency_override_ns(&has_latency_override);
        if (has_latency_override) c->out_latency_ns = override_ns;
    }
    next_wake_ns = rio_now_ns();

    while (__atomic_load_n(&c->running, __ATOMIC_ACQUIRE) != 0u) {
        rio_cb_perform_io_req_t req;
        union {
            rio_cb_perform_io_rep_t rep;
            uint8_t                 raw[128];
        } rx;
        /* AudioTimeStamp.mHostTime MUST be in mach_absolute_time() units, and
         * output presentation host time is shifted forward by the AAudio output
         * latency so AVPlayer / CMTimebase video does not run ahead of audio. */
        uint64_t in_host_ticks = rio_mach_absolute_time();
        uint64_t out_host_ticks = in_host_ticks;
        int kr;

        if (out_enabled) {
            uint64_t lat_ticks = rio_ns_to_mach_ticks(c->out_latency_ns, tb_numer, tb_denom);
            out_host_ticks = in_host_ticks + lat_ticks;
            if (c->last_out_host_time != 0u && out_host_ticks <= c->last_out_host_time) {
                out_host_ticks = c->last_out_host_time + 1u;
            }
            c->last_out_host_time = out_host_ticks;
        }

        if (in_enabled) {
            /* Deliver clean zeroed silence frames on input bus 1 (mic-gated). */
            rio_zero_input_shm(c, frames);
        }

        rio_memset(&req, 0, sizeof(req));
        req.head.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND,
                                            MACH_MSG_TYPE_MAKE_SEND_ONCE);
        req.head.msgh_size = (mach_msg_size_t)sizeof(req);
        req.head.msgh_remote_port = c->io_port;
        req.head.msgh_local_port = c->io_reply_port;
        req.head.msgh_voucher_port = MACH_PORT_NULL;
        req.head.msgh_id = RIO_CB_PERFORM_IO;
        req.ndr.int_rep = 1u;
        req.opaque_ref = c->opaque_ref;
        req.in_frames = in_enabled ? frames : 0u;
        req.out_frames = out_enabled ? frames : 0u;
        rio_pack_timestamp(req.in_ts, c->sample_time, in_host_ticks, 1.0,
                           RIO_TS_SAMPLE_TIME_VALID | RIO_TS_HOST_TIME_VALID |
                               RIO_TS_RATE_SCALAR_VALID);
        rio_pack_timestamp(req.out_ts, c->sample_time, out_host_ticks, 1.0,
                           RIO_TS_SAMPLE_TIME_VALID | RIO_TS_HOST_TIME_VALID |
                               RIO_TS_RATE_SCALAR_VALID);

        kr = ipc_service_send(&req.head, (uint32_t)sizeof(req));
        if (kr != MACH_MSG_SUCCESS) {
            rio_log_str("[audio-rio] pump PerformIO send failed\n");
            break;
        }

        /* Wait for AURemoteIO::IOThread reply (89100), checking stop flag on timeout
         * and enforcing an absolute wait deadline so a stalled IOThread cannot hang. */
        int got_reply = 0;
        uint64_t reply_deadline_ns = rio_now_ns() + (uint64_t)RIO_IO_REPLY_DEADLINE_MS * 1000000ULL;
        for (;;) {
            uint64_t now_ns = rio_now_ns();
            if (now_ns >= reply_deadline_ns) {
                rio_log_str("[audio-rio] pump PerformIO reply deadline exceeded\n");
                break;
            }
            uint64_t rem_ms = (reply_deadline_ns - now_ns + 999999ULL) / 1000000ULL;
            uint32_t slice_ms = (rem_ms > RIO_IO_REPLY_TIMEOUT_MS)
                                    ? RIO_IO_REPLY_TIMEOUT_MS
                                    : (uint32_t)rem_ms;
            if (slice_ms == 0u) slice_ms = 1u;
            rio_memset(&rx, 0, sizeof(rx));
            kr = ipc_msg(&rx, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0u,
                         (uint32_t)sizeof(rx), c->io_reply_port,
                         slice_ms, MACH_PORT_NULL, NULL, 0u);
            if (kr == MACH_MSG_SUCCESS) {
                got_reply = 1;
                break;
            }
            if (kr == MACH_RCV_TIMED_OUT) {
                if (__atomic_load_n(&c->running, __ATOMIC_ACQUIRE) == 0u) break;
                continue;
            }
            break;
        }
        if (!got_reply) break;

        if (rx.rep.head.msgh_id != RIO_CB_PERFORM_IO + 100u ||
            rx.rep.ret_code != KERN_SUCCESS) {
            rio_log_str("[audio-rio] pump PerformIO bad reply\n");
            break;
        }
        rio_stat_inc(&g_rio.stats.callbacks, 1u);

        if (out_enabled) {
            /* Extract rendered PCM (or explicit silence) and stream to ISWA v1 bridge. */
            const void *pcm_ptr;
            uint32_t pcm_flags = 0u;
            uint32_t pcm_bytes = frames * frame_bytes;
            if (rx.rep.out_is_silent != 0u || !c->out_shm) {
                rio_memset(c->scratch_buf, 0, pcm_bytes);
                pcm_ptr = c->scratch_buf;
                pcm_flags = AUDIO_PCM_FLAG_SILENCE;
                rio_stat_inc(&g_rio.stats.silence_frames, frames);
            } else if (c->out_non_interleaved) {
                rio_interleave_planes(c->scratch_buf, (const uint8_t *)c->out_shm,
                                      c->out_plane_stride, c->out_channels,
                                      frames, bps);
                pcm_ptr = c->scratch_buf;
            } else {
                pcm_ptr = c->out_shm;
            }

            uint32_t sent = 0u;
            uint32_t want_ack = (!has_latency_override &&
                                 ((cb_iter % RIO_LATENCY_ACK_PERIOD) == (RIO_LATENCY_ACK_PERIOD - 1u)))
                                    ? 1u
                                    : 0u;
            int brc = audio_bridge_write_pcm(&c->bridge, pcm_ptr, frames, pcm_flags,
                                             want_ack,
                                             RIO_BRIDGE_IO_TIMEOUT_MS, &sent);
            if (sent > 0u) {
                rio_stat_inc(&g_rio.stats.frames_pushed, sent);
            }
            if (!has_latency_override && want_ack && brc == AUDIO_BRIDGE_OK) {
                uint64_t q_frames;
                if (c->bridge.frames_written_hw > c->bridge.frames_read_hw) {
                    q_frames = c->bridge.frames_written_hw - c->bridge.frames_read_hw;
                    if (c->bridge.frames_read_hw == 0u &&
                        q_frames < (uint64_t)c->out_latency_ready_frames) {
                        q_frames = c->out_latency_ready_frames;
                    }
                    uint64_t cap = c->bridge.buffer_capacity_frames;
                    if (cap < c->out_rate / 2u) cap = c->out_rate / 2u;
                    if (q_frames > cap) q_frames = cap;
                } else {
                    q_frames = c->out_latency_ready_frames;
                }
                uint64_t target_ns = rio_frames_to_ns(
                    q_frames + (uint64_t)c->out_latency_hal_frames, c->out_rate);
                c->out_latency_ns = (c->out_latency_ns * 3ULL + target_ns + 2ULL) / 4ULL;
            }
            if (brc != AUDIO_BRIDGE_OK) {
                rio_stat_inc(&g_rio.stats.bridge_errors, 1u);
                /* Distinguish transient Android route/device outage (helper sent
                 * AUDIO_ERR_DISCONNECTED while keeping the Unix socket open to
                 * rebuild AAudio) from dead socket transport or protocol desync. */
                if (brc == AUDIO_BRIDGE_EPROTO ||
                    (brc == AUDIO_BRIDGE_EDISCONN && !audio_bridge_is_connected(&c->bridge))) {
                    break;
                }
            }
            int prc = audio_bridge_poll_events(&c->bridge, 0);
            if (prc == AUDIO_BRIDGE_EPROTO ||
                (prc == AUDIO_BRIDGE_EDISCONN && !audio_bridge_is_connected(&c->bridge))) {
                rio_stat_inc(&g_rio.stats.bridge_errors, 1u);
                break;
            }
            /* Drain queued helper events so the 16-entry ring never overflows
             * across repeated route changes or focus interruptions. */
            audio_event_info_t ev;
            while (audio_bridge_pop_event(&c->bridge, &ev)) {
                rio_log_str("[audio-rio] bridge event kind=");
                rio_log_u64(ev.event_kind);
                rio_log_str(" dev=");
                rio_log_u64((uint64_t)(uint32_t)ev.device_id);
                rio_log_str("\n");
            }
        }

        c->sample_time += (int64_t)frames;
        cb_iter++;
        next_wake_ns += period_ns;
        uint64_t now = rio_now_ns();
        if (now > next_wake_ns + 100000000ULL) {
            next_wake_ns = now;
        } else if (now < next_wake_ns &&
                   __atomic_load_n(&c->running, __ATOMIC_ACQUIRE) != 0u) {
            rio_futex_wait_ns(&c->running, 1u, next_wake_ns - now);
        }
    }

    __atomic_store_n(&c->running, 0u, __ATOMIC_RELEASE);
    rio_futex_wake_all(&c->running);

    if (audio_bridge_is_connected(&c->bridge)) {
        (void)audio_bridge_drain(&c->bridge, RIO_BRIDGE_DRAIN_MS);
        audio_bridge_close(&c->bridge);
    }
}

/* ------------------------------------------------------------------ */
/* Thread spawning (pthread on Linux host, SYS_clone on arm64e iOS)   */
/* ------------------------------------------------------------------ */

static void rio_listener_run(void);

#if !defined(__APPLE__)

static void *rio_listener_pthread(void *arg) {
    (void)arg;
    rio_listener_run();
    return NULL;
}

static void *rio_pump_pthread(void *arg) {
    rio_pump_run((rio_client_t *)arg);
    return NULL;
}

static int rio_spawn_listener(void) {
    return pthread_create(&g_rio.listener_thread, NULL,
                          rio_listener_pthread, NULL) == 0 ? 1 : 0;
}

static int rio_spawn_pump(rio_client_t *c) {
    return pthread_create(&c->pump_thread, NULL, rio_pump_pthread, c) == 0 ? 1 : 0;
}

#else

/* Fixed process-lifetime stacks: one listener + RIO_MAX_CLIENTS pumps.
 * Direct bl _rio_thread_entry avoids PAC function-pointer issues. */
static uint8_t g_rio_stacks[RIO_MAX_CLIENTS + 1u][RIO_THREAD_STACK_BYTES]
    __attribute__((aligned(16)));

__attribute__((used, visibility("hidden")))
void rio_thread_entry(unsigned role) {
    if (role == RIO_MAX_CLIENTS) {
        rio_listener_run();
    } else if (role < RIO_MAX_CLIENTS) {
        rio_pump_run(&g_rio.clients[role]);
    }
}

/* long rio_clone(long flags, void *stack_top, int32_t *tid_ptr, unsigned role)
 * CLONE_PARENT_SETTID | CLONE_CHILD_CLEARTID writes child tid before parent
 * returns and zeroes *tid_ptr + futex-wakes only after kernel leaves stack. */
__asm__(
    ".text\n"
    ".p2align 2\n"
    "_rio_clone:\n"
    "mov x9, x3\n"        /* save role across syscall */
    "mov x4, x2\n"        /* child_tid = tid_ptr */
    "mov x3, #0\n"        /* tls = 0 */
    "mov x8, #220\n"      /* SYS_clone */
    "svc #0\n"
    "cbnz x0, 1f\n"
    "mov x19, x9\n"
    "bl _lsk_thread_private_tsd\n"
    "mov x0, x19\n"
    "bl _rio_thread_entry\n"
    "mov x0, #0\n"
    "mov x8, #93\n"       /* SYS_exit */
    "svc #0\n"
    "1: ret\n"
);
extern long rio_clone(long flags, void *stack_top, int32_t *tid_ptr, unsigned role);

#define RIO_CLONE_FLAGS 0x00350f00L

static int rio_spawn_listener(void) {
    g_rio.listener_tid = 0;
    long r = rio_clone(RIO_CLONE_FLAGS,
                       g_rio_stacks[RIO_MAX_CLIENTS] + RIO_THREAD_STACK_BYTES,
                       &g_rio.listener_tid, RIO_MAX_CLIENTS);
    return r > 0 ? 1 : 0;
}

static int rio_spawn_pump(rio_client_t *c) {
    c->pump_tid = 0;
    long r = rio_clone(RIO_CLONE_FLAGS,
                       g_rio_stacks[c->slot] + RIO_THREAD_STACK_BYTES,
                       &c->pump_tid, c->slot);
    return r > 0 ? 1 : 0;
}

#endif

/* ------------------------------------------------------------------ */
/* MIG reply helpers                                                  */
/* ------------------------------------------------------------------ */

static void rio_send_mig_error(mach_port_name_t reply_port, uint32_t req_id,
                               kern_return_t kr) {
    mig_reply_error_t rep;
    if (reply_port == MACH_PORT_NULL) return;
    rio_memset(&rep, 0, sizeof(rep));
    rep.Head.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0);
    rep.Head.msgh_size = (mach_msg_size_t)sizeof(rep);
    rep.Head.msgh_remote_port = reply_port;
    rep.Head.msgh_local_port = MACH_PORT_NULL;
    rep.Head.msgh_voucher_port = MACH_PORT_NULL;
    rep.Head.msgh_id = req_id + 100u;
    rep.NDR.int_rep = 1u;
    rep.RetCode = kr;
    if (ipc_service_send(&rep.Head, (uint32_t)sizeof(rep)) != MACH_MSG_SUCCESS) {
        (void)ipc_port_deallocate(ipc_task_self(), reply_port);
    }
}

/* ------------------------------------------------------------------ */
/* MIG request handlers (88000..88015)                                */
/* ------------------------------------------------------------------ */

static void rio_handle_get_pid(const mach_msg_header_t *hdr) {
    rio_mig_get_pid_rep_t rep;
    if (hdr->msgh_remote_port == MACH_PORT_NULL) return;
    rio_memset(&rep, 0, sizeof(rep));
    rep.head.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0);
    rep.head.msgh_size = (mach_msg_size_t)sizeof(rep);
    rep.head.msgh_remote_port = hdr->msgh_remote_port;
    rep.head.msgh_id = RIO_MIG_GET_SERVER_PID + 100u;
    rep.ndr.int_rep = 1u;
    rep.ret_code = KERN_SUCCESS;
    rep.server_pid = (uint32_t)sys0(SYS_getpid);
    if (ipc_service_send(&rep.head, (uint32_t)sizeof(rep)) != MACH_MSG_SUCCESS) {
        (void)ipc_port_deallocate(ipc_task_self(), hdr->msgh_remote_port);
    }
}

static void rio_handle_open(const uint8_t *buf, uint32_t size) {
    rio_mig_open_req_t req;
    rio_mig_open_rep_t rep;
    rio_client_t *c = NULL;
    mach_port_name_t reply_port;

    if (size < sizeof(req)) {
        const mach_msg_header_t *h = (const mach_msg_header_t *)buf;
        rio_send_mig_error(h->msgh_remote_port, h->msgh_id, -304 /* MIG_BAD_ARGUMENTS */);
        return;
    }
    rio_memcpy(&req, buf, sizeof(req));
    reply_port = req.base.header.msgh_remote_port;

    if (!(req.base.header.msgh_bits & MACH_MSGH_BITS_COMPLEX) ||
        req.base.body.msgh_descriptor_count != 1u ||
        req.event_port.type != MACH_MSG_PORT_DESCRIPTOR) {
        rio_send_mig_error(reply_port, RIO_MIG_OPEN, -304);
        return;
    }

    for (uint32_t i = 0; i < RIO_MAX_CLIENTS; i++) {
        if (!g_rio.clients[i].in_use) {
            c = &g_rio.clients[i];
            rio_memset(c, 0, sizeof(*c));
            c->in_use = 1u;
            c->slot = i;
            if (++g_rio.next_client_id == 0u) g_rio.next_client_id = 1u;
            c->client_id = g_rio.next_client_id;
            c->opaque_ref = req.opaque_ref;
            c->personality = req.personality;
            c->session_id = req.session_id;
            c->event_port = req.event_port.name;
            audio_bridge_init(&c->bridge);
            rio_stat_inc(&g_rio.stats.opens, 1u);
            break;
        }
    }

    if (!c) {
        if (req.event_port.name != MACH_PORT_NULL) {
            (void)ipc_port_deallocate(ipc_task_self(), req.event_port.name);
        }
        rio_send_mig_error(reply_port, RIO_MIG_OPEN, KERN_RESOURCE_SHORTAGE);
        return;
    }

    rio_log_str("[audio-rio] open client_id=");
    rio_log_u64(c->client_id);
    rio_log_str(" ref=");
    rio_log_u64(c->opaque_ref);
    rio_log_str("\n");

    if (reply_port == MACH_PORT_NULL) return;
    rio_memset(&rep, 0, sizeof(rep));
    rep.head.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0);
    rep.head.msgh_size = (mach_msg_size_t)sizeof(rep);
    rep.head.msgh_remote_port = reply_port;
    rep.head.msgh_id = RIO_MIG_OPEN + 100u;
    rep.ndr.int_rep = 1u;
    rep.ret_code = KERN_SUCCESS;
    rep.client_id = c->client_id;
    if (ipc_service_send(&rep.head, (uint32_t)sizeof(rep)) != MACH_MSG_SUCCESS) {
        (void)ipc_port_deallocate(ipc_task_self(), reply_port);
    }
}

static void rio_handle_initialize(const uint8_t *buf, uint32_t size) {
    rio_mig_init_req_t req;
    rio_mig_init_rep_t rep;
    rio_asbd_t req_out_asbd, req_in_asbd, hw_out_asbd, hw_in_asbd;
    rio_client_t *c;
    mach_port_name_t reply_port;
    mach_port_name_t out_mem_port = MACH_PORT_NULL;
    mach_port_name_t in_mem_port = MACH_PORT_NULL;
    void *out_shm = NULL;
    void *in_shm = NULL;
    uint32_t rate = 48000u, ch = 2u, fmt = AUDIO_FMT_PCM_F32LE, non_interleaved = 0u;
    uint32_t plane_stride = 0u, num_planes = 0u;
    size_t aligned_bytes = 0u;
    uint32_t in_rate = 48000u, in_ch = 2u, in_fmt = AUDIO_FMT_PCM_F32LE, in_non_interleaved = 0u;
    uint32_t in_plane_stride = 0u, in_num_planes = 0u;
    size_t in_aligned_bytes = 0u;
    int in_enabled;
    int out_enabled;

    if (size < sizeof(req)) {
        const mach_msg_header_t *h = (const mach_msg_header_t *)buf;
        rio_send_mig_error(h->msgh_remote_port, h->msgh_id, -304);
        return;
    }
    rio_memcpy(&req, buf, sizeof(req));
    reply_port = req.head.msgh_remote_port;

    c = rio_find_client(req.client_id);
    if (!c) {
        rio_send_mig_error(reply_port, RIO_MIG_INITIALIZE, KERN_INVALID_ARGUMENT);
        return;
    }

    /* Clean up any previous initialization / active IO on re-initialize. */
    rio_stop_client(c);
    rio_unmap_client_shm(c);

    in_enabled = (req.enable_flags & 1u) != 0u;
    out_enabled = (req.enable_flags & 2u) != 0u;

    rio_memcpy(&req_out_asbd, req.out_asbd, sizeof(req_out_asbd));
    rio_memcpy(&req_in_asbd, req.in_asbd, sizeof(req_in_asbd));

    rio_negotiate_output_asbd(&req_out_asbd, &hw_out_asbd, &rate, &ch, &fmt,
                              &non_interleaved);
    if (in_enabled) {
        rio_negotiate_output_asbd(&req_in_asbd, &hw_in_asbd, &in_rate, &in_ch,
                                  &in_fmt, &in_non_interleaved);
        if (out_enabled) {
            /* Lock duplex input/output sample rates so in_frames == out_frames. */
            hw_in_asbd.mSampleRate = hw_out_asbd.mSampleRate;
            in_rate = rate;
        }
    } else {
        hw_in_asbd = hw_out_asbd;
        in_rate = rate;
        in_ch = ch;
        in_fmt = fmt;
        in_non_interleaved = non_interleaved;
    }

    if (audio_remoteio_shm_layout(&hw_out_asbd, &plane_stride, &num_planes,
                                  &aligned_bytes) == 0u) {
        rio_send_mig_error(reply_port, RIO_MIG_INITIALIZE, KERN_INVALID_ARGUMENT);
        return;
    }
    if (in_enabled &&
        audio_remoteio_shm_layout(&hw_in_asbd, &in_plane_stride, &in_num_planes,
                                  &in_aligned_bytes) == 0u) {
        rio_send_mig_error(reply_port, RIO_MIG_INITIALIZE, KERN_INVALID_ARGUMENT);
        return;
    }

    out_mem_port = rio_create_mem_entry(aligned_bytes, &out_shm);
    if (out_mem_port == MACH_PORT_NULL) {
        rio_send_mig_error(reply_port, RIO_MIG_INITIALIZE, KERN_RESOURCE_SHORTAGE);
        return;
    }
    /* Descriptor 2 is validated by 23G90 AURemoteIO::Initialize even for
     * output-only units; when input bus 1 is enabled, size it to match
     * hw_in_asbd's full 4096-frame SharedAudioBuffer and map it RW so the
     * pump can deliver zeroed silence frames. */
    if (in_enabled) {
        in_mem_port = rio_create_mem_entry(in_aligned_bytes, &in_shm);
    } else {
        in_mem_port = rio_create_mem_entry(RIO_GUEST_PAGE_SIZE, NULL);
    }
    if (in_mem_port == MACH_PORT_NULL) {
        (void)ipc_port_deallocate(ipc_task_self(), out_mem_port);
        (void)sys_munmap(out_shm, aligned_bytes);
        rio_send_mig_error(reply_port, RIO_MIG_INITIALIZE, KERN_RESOURCE_SHORTAGE);
        return;
    }

    c->enable_flags = req.enable_flags;
    c->out_asbd = hw_out_asbd;
    c->in_asbd = hw_in_asbd;
    c->out_rate = rate;
    c->out_channels = ch;
    c->out_format = fmt;
    c->out_non_interleaved = non_interleaved;
    c->out_plane_stride = plane_stride;
    c->out_num_planes = num_planes;
    c->out_shm = out_shm;
    c->out_shm_size = aligned_bytes;
    c->in_rate = in_rate;
    c->in_channels = in_ch;
    c->in_format = in_fmt;
    c->in_non_interleaved = in_non_interleaved;
    c->in_plane_stride = in_plane_stride;
    c->in_num_planes = in_num_planes;
    c->in_shm = in_shm;
    c->in_shm_size = in_enabled ? in_aligned_bytes : 0u;
    c->initialized = 1u;
    rio_stat_inc(&g_rio.stats.inits, 1u);

    rio_log_str("[audio-rio] init client_id=");
    rio_log_u64(c->client_id);
    rio_log_str(" rate=");
    rio_log_u64(rate);
    rio_log_str(" ch=");
    rio_log_u64(ch);
    rio_log_str(fmt == AUDIO_FMT_PCM_F32LE ? " fmt=f32" : " fmt=s16");
    rio_log_str(non_interleaved ? " planar" : " interleaved");
    rio_log_str(" shm=");
    rio_log_u64((uint64_t)aligned_bytes);
    rio_log_str("\n");

    if (reply_port == MACH_PORT_NULL) {
        (void)ipc_port_deallocate(ipc_task_self(), out_mem_port);
        (void)ipc_port_deallocate(ipc_task_self(), in_mem_port);
        return;
    }

    rio_memset(&rep, 0, sizeof(rep));
    rep.base.header.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0) |
                                MACH_MSGH_BITS_COMPLEX;
    rep.base.header.msgh_size = (mach_msg_size_t)sizeof(rep);
    rep.base.header.msgh_remote_port = reply_port;
    rep.base.header.msgh_id = RIO_MIG_INITIALIZE + 100u;
    rep.base.body.msgh_descriptor_count = 3u;

    /* 23G90 ParseLayouts (0x23d511cb8): direction, then the serialized
     * AudioChannelLayout. Only describe a stereo hardware output; an absent
     * direction has no record. IPC copies these bytes into receiver-owned VM. */
    static const uint32_t stereo_output_layout[] = {
        0x80000001u,        /* output record */
        (101u << 16) | 2u,  /* kAudioChannelLayoutTag_Stereo */
        0u, 0u              /* bitmap, description count */
    };
    rep.layout_ool.type = MACH_MSG_OOL_DESCRIPTOR;
    if ((req.enable_flags & 2u) && ch == 2u) {
        rep.layout_ool.address = (uintptr_t)stereo_output_layout;
        rep.layout_ool.size = sizeof(stereo_output_layout);
    }
    rep.layout_ool_size = rep.layout_ool.size;

    /* Descriptor 1: output SharedAudioBuffer mem_entry (MOVE_SEND -> PORT_SEND) */
    rep.out_mem_port.name = out_mem_port;
    rep.out_mem_port.disposition = MACH_MSG_TYPE_MOVE_SEND;
    rep.out_mem_port.type = MACH_MSG_PORT_DESCRIPTOR;

    /* Descriptor 2: input SharedAudioBuffer mem_entry (MOVE_SEND -> PORT_SEND) */
    rep.in_mem_port.name = in_mem_port;
    rep.in_mem_port.disposition = MACH_MSG_TYPE_MOVE_SEND;
    rep.in_mem_port.type = MACH_MSG_PORT_DESCRIPTOR;

    rep.ndr.int_rep = 1u;
    rio_memcpy(rep.hw_out_asbd, &hw_out_asbd, sizeof(hw_out_asbd));
    rio_memcpy(rep.hw_in_asbd, &hw_in_asbd, sizeof(hw_in_asbd));
    rep.max_frames_per_slice = RIO_DEFAULT_MAX_SLICE_FRAMES;

    if (ipc_service_send(&rep.base.header, (uint32_t)sizeof(rep)) != MACH_MSG_SUCCESS) {
        (void)ipc_port_deallocate(ipc_task_self(), out_mem_port);
        (void)ipc_port_deallocate(ipc_task_self(), in_mem_port);
        (void)ipc_port_deallocate(ipc_task_self(), reply_port);
    }
}

static void rio_handle_prestart(const uint8_t *buf, uint32_t size) {
    rio_mig_client_req_t req;
    rio_mig_prestart_rep_t rep;
    rio_client_t *c;

    if (size < sizeof(req)) {
        const mach_msg_header_t *h = (const mach_msg_header_t *)buf;
        rio_send_mig_error(h->msgh_remote_port, h->msgh_id, -304);
        return;
    }
    rio_memcpy(&req, buf, sizeof(req));
    c = rio_find_client(req.client_id);
    if (!c) {
        rio_send_mig_error(req.head.msgh_remote_port, RIO_MIG_PRESTART, KERN_INVALID_ARGUMENT);
        return;
    }
    if (req.head.msgh_remote_port == MACH_PORT_NULL) return;

    rio_memset(&rep, 0, sizeof(rep));
    rep.head.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0);
    rep.head.msgh_size = (mach_msg_size_t)sizeof(rep);
    rep.head.msgh_remote_port = req.head.msgh_remote_port;
    rep.head.msgh_id = RIO_MIG_PRESTART + 100u;
    rep.ndr.int_rep = 1u;
    rep.ret_code = KERN_SUCCESS;
    rep.needs_reinit = c->initialized ? 0u : 1u;
    if (ipc_service_send(&rep.head, (uint32_t)sizeof(rep)) != MACH_MSG_SUCCESS) {
        (void)ipc_port_deallocate(ipc_task_self(), req.head.msgh_remote_port);
    }
}

static void rio_handle_start_io(const uint8_t *buf, uint32_t size) {
    rio_mig_start_req_t req;
    rio_mig_start_rep_t rep;
    rio_client_t *c;
    mach_port_name_t reply_port;
    mach_port_name_t io_port;
    int32_t out_status = RIO_OSSTATUS_OK;

    if (size < sizeof(req)) {
        const mach_msg_header_t *h = (const mach_msg_header_t *)buf;
        rio_send_mig_error(h->msgh_remote_port, h->msgh_id, -304);
        return;
    }
    rio_memcpy(&req, buf, sizeof(req));
    reply_port = req.base.header.msgh_remote_port;

    if (!(req.base.header.msgh_bits & MACH_MSGH_BITS_COMPLEX) ||
        req.base.body.msgh_descriptor_count != 1u ||
        req.io_port.type != MACH_MSG_PORT_DESCRIPTOR) {
        rio_send_mig_error(reply_port, RIO_MIG_START_IO, -304);
        return;
    }
    io_port = req.io_port.name;

    c = rio_find_client(req.client_id);
    if (!c || !c->initialized || !c->out_shm || io_port == MACH_PORT_NULL ||
        (c->enable_flags & 3u) == 0u ||
        ((c->enable_flags & 1u) != 0u && !c->in_shm)) {
        if (io_port != MACH_PORT_NULL) {
            (void)ipc_port_deallocate(ipc_task_self(), io_port);
        }
        out_status = RIO_OSSTATUS_CANNOT_DO;
        goto send_reply;
    }

    /* Stop any previous active run on this instance cleanly. */
    rio_stop_client(c);

    if (ipc_port_allocate(ipc_task_self(), MACH_PORT_RIGHT_RECEIVE,
                          &c->io_reply_port) != KERN_SUCCESS) {
        (void)ipc_port_deallocate(ipc_task_self(), io_port);
        out_status = RIO_OSSTATUS_CANNOT_DO;
        goto send_reply;
    }

    audio_bridge_init(&c->bridge);
    uint32_t burst = RIO_DEFAULT_BURST_FRAMES;
    c->out_latency_ready_frames = 0u;
    c->out_latency_hal_frames = 0u;
    c->out_latency_ns = 0u;
    c->last_out_host_time = 0u;
    if ((c->enable_flags & 2u) != 0u) {
        int brc = audio_bridge_connect(&c->bridge, g_rio.sock_path,
                                       AUDIO_TRANSPORT_AUTO,
                                       AUDIO_BRIDGE_DEFAULT_CONNECT_TIMEOUT_MS);
        if (brc != AUDIO_BRIDGE_OK) {
            rio_stat_inc(&g_rio.stats.bridge_errors, 1u);
            (void)ipc_port_destroy(ipc_task_self(), c->io_reply_port);
            c->io_reply_port = MACH_PORT_NULL;
            (void)ipc_port_deallocate(ipc_task_self(), io_port);
            out_status = RIO_OSSTATUS_CANNOT_DO;
            goto send_reply;
        }
        audio_bridge_set_io_timeout(&c->bridge, RIO_BRIDGE_IO_TIMEOUT_MS);

        audio_open_params_t op;
        rio_memset(&op, 0, sizeof(op));
        op.sample_rate = c->out_rate;
        op.channels = c->out_channels;
        op.format = c->out_format;
        op.buffer_frames = 0u;
        op.usage = AUDIO_USAGE_MEDIA;
        op.content_type = AUDIO_CONTENT_MUSIC;
        op.open_flags = AUDIO_OPEN_FLAG_LOW_LATENCY;

        audio_ready_info_t ready;
        rio_memset(&ready, 0, sizeof(ready));
        brc = audio_bridge_open(&c->bridge, &op, &ready);
        if (brc != AUDIO_BRIDGE_OK ||
            ready.sample_rate != c->out_rate ||
            ready.channels != c->out_channels ||
            ready.format != c->out_format) {
            rio_stat_inc(&g_rio.stats.bridge_errors, 1u);
            audio_bridge_close(&c->bridge);
            (void)ipc_port_destroy(ipc_task_self(), c->io_reply_port);
            c->io_reply_port = MACH_PORT_NULL;
            (void)ipc_port_deallocate(ipc_task_self(), io_port);
            out_status = RIO_OSSTATUS_CANNOT_DO;
            goto send_reply;
        }

        burst = ready.frames_per_burst;
        if (burst < 64u || burst > RIO_MAX_BURST_FRAMES) {
            burst = RIO_DEFAULT_BURST_FRAMES;
        }
        uint32_t ready_buf = ready.buffer_size_frames ? ready.buffer_size_frames : (burst * 2u);
        uint32_t hal_f = rio_compute_hal_frames(c->out_rate, burst,
                                                ready.perf_mode, ready.sharing_mode);
        c->out_latency_ready_frames = ready_buf;
        c->out_latency_hal_frames = hal_f;
        c->out_latency_ns = rio_frames_to_ns((uint64_t)ready_buf + (uint64_t)hal_f, c->out_rate);
    }
    c->burst_frames = burst;
    c->io_port = io_port;
    __atomic_store_n(&c->running, 1u, __ATOMIC_RELEASE);

    if (!rio_spawn_pump(c)) {
        __atomic_store_n(&c->running, 0u, __ATOMIC_RELEASE);
        audio_bridge_close(&c->bridge);
        (void)ipc_port_destroy(ipc_task_self(), c->io_reply_port);
        c->io_reply_port = MACH_PORT_NULL;
        (void)ipc_port_deallocate(ipc_task_self(), c->io_port);
        c->io_port = MACH_PORT_NULL;
        out_status = RIO_OSSTATUS_CANNOT_DO;
        goto send_reply;
    }
    c->pump_started = 1u;
    rio_stat_inc(&g_rio.stats.starts, 1u);

    rio_log_str("[audio-rio] start client_id=");
    rio_log_u64(c->client_id);
    rio_log_str(" burst=");
    rio_log_u64(c->burst_frames);
    rio_log_str("\n");

send_reply:
    if (reply_port == MACH_PORT_NULL) return;
    rio_memset(&rep, 0, sizeof(rep));
    rep.head.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0);
    rep.head.msgh_size = (mach_msg_size_t)sizeof(rep);
    rep.head.msgh_remote_port = reply_port;
    rep.head.msgh_id = RIO_MIG_START_IO + 100u;
    rep.ndr.int_rep = 1u;
    rep.ret_code = KERN_SUCCESS;
    rep.out_status = out_status;
    if (ipc_service_send(&rep.head, (uint32_t)sizeof(rep)) != MACH_MSG_SUCCESS) {
        (void)ipc_port_deallocate(ipc_task_self(), reply_port);
    }
}

static void rio_handle_stop_io(const uint8_t *buf, uint32_t size, int has_reply) {
    rio_mig_client_req_t req;
    rio_client_t *c;
    kern_return_t kr = KERN_SUCCESS;

    if (size < sizeof(req)) {
        if (has_reply) {
            const mach_msg_header_t *h = (const mach_msg_header_t *)buf;
            rio_send_mig_error(h->msgh_remote_port, h->msgh_id, -304);
        }
        return;
    }
    rio_memcpy(&req, buf, sizeof(req));
    c = rio_find_client(req.client_id);
    if (c) {
        rio_stop_client(c);
        rio_log_str("[audio-rio] stop client_id=");
        rio_log_u64(c->client_id);
        rio_log_str("\n");
    } else {
        kr = KERN_INVALID_ARGUMENT;
    }
    if (has_reply) {
        rio_send_mig_error(req.head.msgh_remote_port, req.head.msgh_id, kr);
    }
}

static void rio_handle_uninitialize(const uint8_t *buf, uint32_t size) {
    rio_mig_client_req_t req;
    rio_client_t *c;
    kern_return_t kr = KERN_SUCCESS;

    if (size < sizeof(req)) {
        const mach_msg_header_t *h = (const mach_msg_header_t *)buf;
        rio_send_mig_error(h->msgh_remote_port, h->msgh_id, -304);
        return;
    }
    rio_memcpy(&req, buf, sizeof(req));
    c = rio_find_client(req.client_id);
    if (c) {
        rio_stop_client(c);
        rio_unmap_client_shm(c);
        rio_stat_inc(&g_rio.stats.uninits, 1u);
    } else {
        kr = KERN_INVALID_ARGUMENT;
    }
    rio_send_mig_error(req.head.msgh_remote_port, RIO_MIG_UNINITIALIZE, kr);
}

static void rio_handle_close(const uint8_t *buf, uint32_t size) {
    rio_mig_client_req_t req;
    rio_client_t *c;
    kern_return_t kr = KERN_SUCCESS;

    if (size < sizeof(req)) {
        const mach_msg_header_t *h = (const mach_msg_header_t *)buf;
        rio_send_mig_error(h->msgh_remote_port, h->msgh_id, -304);
        return;
    }
    rio_memcpy(&req, buf, sizeof(req));
    c = rio_find_client(req.client_id);
    if (c) {
        rio_stop_client(c);
        rio_unmap_client_shm(c);
        if (c->event_port != MACH_PORT_NULL) {
            (void)ipc_port_deallocate(ipc_task_self(), c->event_port);
            c->event_port = MACH_PORT_NULL;
        }
        c->in_use = 0u;
        c->client_id = 0u;
        rio_stat_inc(&g_rio.stats.closes, 1u);
    } else {
        kr = KERN_INVALID_ARGUMENT;
    }
    rio_send_mig_error(req.head.msgh_remote_port, RIO_MIG_CLOSE, kr);
}

static void rio_handle_set_property(const uint8_t *buf, uint32_t size) {
    rio_mig_set_prop_req_t req;
    const mach_msg_header_t *h = (const mach_msg_header_t *)buf;
    if (size >= sizeof(req)) {
        rio_memcpy(&req, buf, sizeof(req));
        if ((req.base.header.msgh_bits & MACH_MSGH_BITS_COMPLEX) &&
            req.base.body.msgh_descriptor_count >= 1u &&
            req.data_ool[11] == MACH_MSG_OOL_DESCRIPTOR) {
            uint64_t addr = 0u;
            uint32_t ool_sz = 0u;
            rio_memcpy(&addr, req.data_ool, 8u);
            rio_memcpy(&ool_sz, req.data_ool + 12, 4u);
            if (addr != 0u && ool_sz > 0u) {
                (void)mach_vm_deallocate(ipc_task_self(), addr, ool_sz);
            }
        }
        rio_send_mig_error(req.base.header.msgh_remote_port, RIO_MIG_SET_PROPERTY, KERN_SUCCESS);
        return;
    }
    rio_send_mig_error(h->msgh_remote_port, RIO_MIG_SET_PROPERTY, -304);
}

static void rio_dispatch_msg(uint8_t *buf, uint32_t size) {
    mach_msg_header_t hdr;
    if (size < sizeof(hdr)) return;
    rio_memcpy(&hdr, buf, sizeof(hdr));

    switch (hdr.msgh_id) {
        case RIO_MIG_GET_SERVER_PID:
            rio_handle_get_pid(&hdr);
            break;
        case RIO_MIG_OPEN:
            rio_handle_open(buf, size);
            break;
        case RIO_MIG_CLOSE:
            rio_handle_close(buf, size);
            break;
        case RIO_MIG_INITIALIZE:
            rio_handle_initialize(buf, size);
            break;
        case RIO_MIG_UNINITIALIZE:
            rio_handle_uninitialize(buf, size);
            break;
        case RIO_MIG_PRESTART:
            rio_handle_prestart(buf, size);
            break;
        case RIO_MIG_GET_WORKGROUP:
            /* Returning KERN_FAILURE causes 23G90 AURemoteIO::fetchWorkgroup
             * to set workgroup=NULL cleanly without error. */
            rio_send_mig_error(hdr.msgh_remote_port, RIO_MIG_GET_WORKGROUP, KERN_FAILURE);
            break;
        case RIO_MIG_START_IO:
            rio_handle_start_io(buf, size);
            break;
        case RIO_MIG_STOP_IO:
            rio_handle_stop_io(buf, size, 1);
            break;
        case RIO_MIG_STOP_IO_ASYNC:
            rio_handle_stop_io(buf, size, 0);
            break;
        case RIO_MIG_GET_PROPERTY:
            rio_send_mig_error(hdr.msgh_remote_port, RIO_MIG_GET_PROPERTY,
                               RIO_OSSTATUS_INVALID_PROP);
            break;
        case RIO_MIG_SET_PROPERTY:
            rio_handle_set_property(buf, size);
            break;
        default: {
            mach_msg_header_t *mh = (mach_msg_header_t *)buf;
            mach_port_name_t rp = mh->msgh_remote_port;
            mh->msgh_remote_port = MACH_PORT_NULL;
            ipc_msg_destroy(buf);
            rio_send_mig_error(rp, hdr.msgh_id, -301 /* MIG_BAD_ID */);
            break;
        }
    }
}

static void rio_listener_run(void) {
    uint8_t buf[512];
    for (;;) {
        if (__atomic_load_n(&g_rio.shutting_down, __ATOMIC_ACQUIRE) != 0u) break;
        rio_memset(buf, 0, sizeof(buf));
        int kr = ipc_msg(buf, MACH_RCV_MSG, 0u, (uint32_t)sizeof(buf),
                         g_rio.service_port, MACH_MSG_TIMEOUT_NONE,
                         MACH_PORT_NULL, NULL, 0u);
        if (kr == MACH_RCV_PORT_DIED || kr == MACH_RCV_INVALID_NAME) break;
        if (kr != MACH_MSG_SUCCESS) continue;
        mach_msg_header_t *hdr = (mach_msg_header_t *)buf;
        rio_dispatch_msg(buf, hdr->msgh_size);
    }

    for (uint32_t i = 0; i < RIO_MAX_CLIENTS; i++) {
        rio_client_t *c = &g_rio.clients[i];
        if (!c->in_use) continue;
        rio_stop_client(c);
        rio_unmap_client_shm(c);
        if (c->event_port != MACH_PORT_NULL) {
            (void)ipc_port_deallocate(ipc_task_self(), c->event_port);
            c->event_port = MACH_PORT_NULL;
        }
        c->in_use = 0u;
    }
}

/* ------------------------------------------------------------------ */
/* Bootstrap registration via LAUNCHD_ROUTINE_REGISTER (0xcc)         */
/* ------------------------------------------------------------------ */

static int rio_bootstrap_register(const char *name, mach_port_name_t port_name) {
    uint8_t msg[512];
    uint8_t dict[256];
    xw_builder b;
    int r;

    if (xw_builder_init(&b, dict, sizeof(dict)) != XW_OK) return KERN_NO_SPACE;
    r = xw_dict_begin(&b);
    if (r == XW_OK) r = xw_dict_add_uint64(&b, "type", 7u);
    if (r == XW_OK) r = xw_dict_add_uint64(&b, "handle", 0u);
    if (r == XW_OK) r = xw_dict_add_string(&b, "name", name);
    if (r == XW_OK) r = xw_dict_add_mach_send(&b, "port", (uint64_t)port_name,
                                              MACH_MSG_TYPE_COPY_SEND);
    if (r == XW_OK) r = xw_dict_add_uint64(&b, "flags", 0u);
    if (r == XW_OK) r = xw_dict_end(&b);
    if (r != XW_OK) return KERN_NO_SPACE;

    uint32_t dict_len = (uint32_t)xw_builder_len(&b);
    mach_port_name_t reply_port = MACH_PORT_NULL;
    if (ipc_port_allocate(ipc_task_self(), MACH_PORT_RIGHT_RECEIVE, &reply_port) != KERN_SUCCESS) {
        return KERN_RESOURCE_SHORTAGE;
    }

    rio_memset(msg, 0, sizeof(msg));
    mach_msg_header_t *hdr = (mach_msg_header_t *)msg;
    hdr->msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND,
                                    MACH_MSG_TYPE_MAKE_SEND_ONCE) |
                     MACH_MSGH_BITS_COMPLEX;
    hdr->msgh_size = (mach_msg_size_t)(sizeof(mach_msg_header_t) +
                                       sizeof(mach_msg_body_t) +
                                       sizeof(mach_msg_port_descriptor_t) +
                                       dict_len);
    hdr->msgh_remote_port = SVCHOST_BOOTSTRAP_PORT;
    hdr->msgh_local_port = reply_port;
    hdr->msgh_voucher_port = MACH_PORT_NULL;
    hdr->msgh_id = SVCHOST_REQUEST_MSGH_ID | LAUNCHD_ROUTINE_REGISTER;

    mach_msg_body_t *body = (mach_msg_body_t *)(hdr + 1);
    body->msgh_descriptor_count = 1u;
    mach_msg_port_descriptor_t *desc = (mach_msg_port_descriptor_t *)(body + 1);
    desc->name = port_name;
    desc->pad1 = 0u;
    desc->pad2 = 0u;
    desc->disposition = MACH_MSG_TYPE_COPY_SEND;
    desc->type = MACH_MSG_PORT_DESCRIPTOR;
    rio_memcpy((uint8_t *)(desc + 1), dict, dict_len);

    int kr = ipc_msg(msg, MACH_SEND_MSG | MACH_RCV_MSG, hdr->msgh_size,
                     (uint32_t)sizeof(msg), reply_port, MACH_MSG_TIMEOUT_NONE,
                     MACH_PORT_NULL, NULL, 0u);
    (void)ipc_port_destroy(ipc_task_self(), reply_port);
    if (kr != MACH_MSG_SUCCESS) return kr;

    xw_envelope env;
    xw_reader rd;
    xw_value v;
    int64_t err_val = -1;
    if (xw_envelope_parse(msg, ((const mach_msg_header_t *)msg)->msgh_size, &env) != XW_OK ||
        xw_reader_init(&rd, env.payload, env.payload_len, env.descs, env.ndescs) != XW_OK ||
        xw_dict_find(&rd, "error", &v) != XW_OK ||
        xw_as_int64(&v, &err_val) != XW_OK) {
        return KERN_FAILURE;
    }
    return (err_val == 0) ? KERN_SUCCESS : (int)err_val;
}

/* ------------------------------------------------------------------ */
/* Public lifecycle API                                               */
/* ------------------------------------------------------------------ */

int audio_remoteio_start(mach_port_name_t service_port, const char *sock_path) {
    int rc = KERN_SUCCESS;
    if (service_port == MACH_PORT_NULL || !sock_path || sock_path[0] == '\0') {
        return KERN_INVALID_ARGUMENT;
    }
    rio_lock_acquire(&g_rio.lock);
    if (g_rio.started) {
        rio_lock_release(&g_rio.lock);
        return KERN_SUCCESS;
    }
    rio_memset(&g_rio.stats, 0, sizeof(g_rio.stats));
    rio_memset(g_rio.clients, 0, sizeof(g_rio.clients));
    g_rio.shutting_down = 0u;
    g_rio.service_port = service_port;
    rio_strlcpy(g_rio.sock_path, sock_path, sizeof(g_rio.sock_path));
    if (!rio_spawn_listener()) {
        g_rio.service_port = MACH_PORT_NULL;
        rc = KERN_RESOURCE_SHORTAGE;
    } else {
        g_rio.started = 1u;
    }
    rio_lock_release(&g_rio.lock);
    return rc;
}

int audio_remoteio_init(void) {
    const char *sock = lsk_getenv("IOSWINE_AUDIO_SOCK");
    const char *opt = lsk_getenv("IOSWINE_AUDIO_REMOTEIO");
    if (!sock || sock[0] == '\0') return KERN_SUCCESS;
    if (opt && opt[0] == '0' && opt[1] == '\0') return KERN_SUCCESS;

    rio_lock_acquire(&g_rio.lock);
    if (g_rio.started) {
        rio_lock_release(&g_rio.lock);
        return KERN_SUCCESS;
    }
    rio_lock_release(&g_rio.lock);

    mach_port_name_t port = MACH_PORT_NULL;
    int kr = ipc_port_allocate(ipc_task_self(), MACH_PORT_RIGHT_RECEIVE, &port);
    if (kr != KERN_SUCCESS || port == MACH_PORT_NULL) return KERN_RESOURCE_SHORTAGE;

    kr = ipc_port_insert_right(ipc_task_self(), port, port, MACH_MSG_TYPE_MAKE_SEND);
    if (kr != KERN_SUCCESS) {
        (void)ipc_port_destroy(ipc_task_self(), port);
        return kr;
    }

    kr = rio_bootstrap_register(AUDIO_REMOTEIO_SERVICE_NAME, port);
    if (kr != KERN_SUCCESS) {
        (void)ipc_port_destroy(ipc_task_self(), port);
        return kr;
    }

    kr = audio_remoteio_start(port, sock);
    if (kr != KERN_SUCCESS) {
        (void)ipc_port_destroy(ipc_task_self(), port);
        return kr;
    }

    rio_log_str("[audio-rio] registered com.apple.audio.AURemoteIOServer sock=");
    rio_log_str(sock);
    rio_log_str("\n");
    return KERN_SUCCESS;
}

void audio_remoteio_shutdown(void) {
    rio_lock_acquire(&g_rio.lock);
    if (!g_rio.started) {
        rio_lock_release(&g_rio.lock);
        return;
    }
    __atomic_store_n(&g_rio.shutting_down, 1u, __ATOMIC_RELEASE);
    mach_port_name_t port = g_rio.service_port;
    g_rio.service_port = MACH_PORT_NULL;
    if (port != MACH_PORT_NULL) {
        (void)ipc_port_destroy(ipc_task_self(), port);
    }
    rio_lock_release(&g_rio.lock);

#if !defined(__APPLE__)
    (void)pthread_join(g_rio.listener_thread, NULL);
#else
    for (;;) {
        int32_t tid = __atomic_load_n(&g_rio.listener_tid, __ATOMIC_ACQUIRE);
        if (tid == 0) break;
        rio_futex_wait_ns((uint32_t *)&g_rio.listener_tid, (uint32_t)tid, 10000000ULL);
    }
#endif

    rio_lock_acquire(&g_rio.lock);
    g_rio.started = 0u;
    g_rio.shutting_down = 0u;
    g_rio.sock_path[0] = '\0';
    rio_lock_release(&g_rio.lock);
}

void audio_remoteio_get_stats(audio_remoteio_stats_t *out) {
    if (!out) return;
    out->opens = __atomic_load_n(&g_rio.stats.opens, __ATOMIC_RELAXED);
    out->closes = __atomic_load_n(&g_rio.stats.closes, __ATOMIC_RELAXED);
    out->inits = __atomic_load_n(&g_rio.stats.inits, __ATOMIC_RELAXED);
    out->uninits = __atomic_load_n(&g_rio.stats.uninits, __ATOMIC_RELAXED);
    out->starts = __atomic_load_n(&g_rio.stats.starts, __ATOMIC_RELAXED);
    out->stops = __atomic_load_n(&g_rio.stats.stops, __ATOMIC_RELAXED);
    out->callbacks = __atomic_load_n(&g_rio.stats.callbacks, __ATOMIC_RELAXED);
    out->frames_pushed = __atomic_load_n(&g_rio.stats.frames_pushed, __ATOMIC_RELAXED);
    out->silence_frames = __atomic_load_n(&g_rio.stats.silence_frames, __ATOMIC_RELAXED);
    out->bridge_errors = __atomic_load_n(&g_rio.stats.bridge_errors, __ATOMIC_RELAXED);
    uint32_t active = 0u, running = 0u;
    for (uint32_t i = 0; i < RIO_MAX_CLIENTS; i++) {
        if (__atomic_load_n(&g_rio.clients[i].in_use, __ATOMIC_RELAXED)) active++;
        if (__atomic_load_n(&g_rio.clients[i].running, __ATOMIC_RELAXED)) running++;
    }
    out->active_clients = active;
    out->running_clients = running;
}
