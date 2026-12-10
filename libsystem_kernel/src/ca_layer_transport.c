/* SPDX-License-Identifier: MIT */
#include "ca_layer_transport.h"
#include "ca_prof.h"
#include "../../gpu/metal-plugin/wire.h"
#include "../../gpu/metal-plugin/layer_scene.h"
#ifdef CA_LAYER_TRANSPORT_TEST
#include <errno.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <unistd.h>
#include <sys/syscall.h>
static long ls_sys(long n, long a, long b, long c, long d, long e, long f) {
    long rc = syscall(n, a, b, c, d, e, f);
    return rc < 0 ? -errno : rc;
}
#define sys6 ls_sys
#define ca_getenv getenv
#define sys1(n, a) ls_sys(n, a, 0, 0, 0, 0, 0)
#define sys3(n, a, b, c) ls_sys(n, a, (long)(b), c, 0, 0, 0)
#define sys5(n, a, b, c, d, e) ls_sys(n, a, b, c, (long)(d), e, 0)
#else
#include "linux.h"
extern const char *lsk_getenv(const char *);
#define ca_getenv lsk_getenv
#endif

static int sock = -1;
static int scanout_ready;
static int supports_upload_batch;
static int supports_timing;
static int timing_active;
static int connection_flags;
/* Presenter timeline from the latest scanout-timing-v1 op20 reply. One writer
 * (the thread owning the socket), readers on any thread: a sequence lock. */
static struct {
    uint32_t seq;
    ca_presenter_timing t;
} timeline;
enum { CA_CONFIG_RECEIPTS_BIT = 1u << 31, CA_CONFIG_TIMING_BIT = 1u << 30 };
enum { OP_UPLOAD_BATCH = 23 };
static int trace_uploads;
/* Successful upload round trips since the preceding submitted CA scene. */
static uint64_t upload_count, upload_bytes, upload_ns;

static uint64_t clock_ns(void) {
    long ts[2];
    if (sys3(SYS_clock_gettime, 1 /* CLOCK_MONOTONIC */, ts, 0) != 0)
        return 0;
    return (uint64_t)ts[0] * 1000000000 + ts[1];
}

static void report_uploads(uint32_t frame) {
    /* No libc formatter in the guest. Four u64 fields fit in 4 * (20 + 1) bytes. */
    char line[128] = "CA_UPLOAD_RTT ";
    size_t n = sizeof("CA_UPLOAD_RTT ") - 1;
    uint64_t fields[] = {frame, upload_count, upload_bytes, upload_ns};
    for (unsigned i = 0; i < 4; ++i) {
        char digits[20];
        unsigned d = 0;
        do {
            digits[d++] = '0' + fields[i] % 10;
            fields[i] /= 10;
        } while (fields[i]);
        while (d) line[n++] = digits[--d];
        line[n++] = i == 3 ? '\n' : ',';
    }
    (void)sys3(SYS_write, 2, line, n);
    upload_count = upload_bytes = upload_ns = 0;
}

static void lose_socket(void) {
    if (sock >= 0)
        sys1(SYS_close, sock);
    sock = -1;
    scanout_ready = 0;
    supports_upload_batch = 0;
    supports_timing = 0;
    timing_active = 0;
    connection_flags = 0;
}

static void publish_timeline(const ca_presenter_timing *t) {
    uint32_t seq = __atomic_load_n(&timeline.seq, __ATOMIC_RELAXED);
    __atomic_store_n(&timeline.seq, seq + 1, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    __atomic_store_n(&timeline.t.latch_ns, t->latch_ns, __ATOMIC_RELAXED);
    __atomic_store_n(&timeline.t.period_ns, t->period_ns, __ATOMIC_RELAXED);
    __atomic_store_n(&timeline.t.reply_ns, t->reply_ns, __ATOMIC_RELAXED);
    __atomic_store_n(&timeline.t.held, t->held, __ATOMIC_RELAXED);
    __atomic_store_n(&timeline.t.credits, t->credits, __ATOMIC_RELAXED);
    __atomic_store_n(&timeline.seq, seq + 2, __ATOMIC_RELEASE);
}

int ca_layer_presenter_timing(ca_presenter_timing *out) {
    ca_presenter_timing t;
    uint32_t a, b;
    do {
        a = __atomic_load_n(&timeline.seq, __ATOMIC_ACQUIRE);
        t.latch_ns = __atomic_load_n(&timeline.t.latch_ns, __ATOMIC_RELAXED);
        t.period_ns = __atomic_load_n(&timeline.t.period_ns, __ATOMIC_RELAXED);
        t.reply_ns = __atomic_load_n(&timeline.t.reply_ns, __ATOMIC_RELAXED);
        t.held = __atomic_load_n(&timeline.t.held, __ATOMIC_RELAXED);
        t.credits = __atomic_load_n(&timeline.t.credits, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        b = __atomic_load_n(&timeline.seq, __ATOMIC_RELAXED);
    } while (a != b || (a & 1));
    if (out)
        *out = t;
    return t.reply_ns > 0;
}

int ca_layer_presenter_busy(int64_t now_ns) {
    ca_presenter_timing t;
    if (!ca_layer_presenter_timing(&t) || !t.credits || t.held < t.credits || now_ns < t.reply_ns)
        return 0;
    /* The next submit would wait in the helper for a COMPLETE, which comes
     * with the next latch: until then a capture can only block main. */
    int64_t until = t.reply_ns + 4000000;
    if (t.period_ns > 0 && t.latch_ns > 0 && t.latch_ns <= t.reply_ns)
        until = t.latch_ns + ((t.reply_ns - t.latch_ns) / t.period_ns + 1) * t.period_ns;
    if (until > t.reply_ns + 50000000)
        until = t.reply_ns + 50000000;
    return now_ns < until;
}

typedef struct {
    void *iov_base;
    size_t iov_len;
} ca_iovec_t;

typedef struct {
    void *msg_name;
    uint32_t msg_namelen;
    uint32_t pad0;
    ca_iovec_t *msg_iov;
    size_t msg_iovlen;
    void *msg_control;
    size_t msg_controllen;
    int msg_flags;
    int pad1;
} ca_msghdr_t;

#ifdef CA_LAYER_TRANSPORT_TEST
_Static_assert(sizeof(ca_iovec_t) == sizeof(struct iovec), "iovec size mismatch");
_Static_assert(sizeof(ca_msghdr_t) == sizeof(struct msghdr), "msghdr size mismatch");
_Static_assert(offsetof(ca_msghdr_t, msg_iov) == offsetof(struct msghdr, msg_iov), "msghdr iov offset");
_Static_assert(offsetof(ca_msghdr_t, msg_iovlen) == offsetof(struct msghdr, msg_iovlen), "msghdr iovlen offset");
#endif

static int transfer(void *data, size_t len, int send) {
    unsigned char *p = data;
    while (len) {
        long n = send ? sys6(SYS_sendto, sock, (long)p, len, 0x4000 /* MSG_NOSIGNAL */, 0, 0)
                      : sys3(SYS_read, sock, p, len);
        if (n == -4)
            continue;
        if (n <= 0)
            return 0;
        p += n;
        len -= (size_t)n;
    }
    return 1;
}

static int send_iov(ca_iovec_t *iov, size_t count) {
    size_t idx = 0;
    while (idx < count) {
        if (!iov[idx].iov_len) {
            ++idx;
            continue;
        }
        ca_msghdr_t m = {.msg_iov = iov + idx, .msg_iovlen = count - idx};
        long n = sys3(SYS_sendmsg, sock, &m, 0x4000 /* MSG_NOSIGNAL */);
        if (n == -4)
            continue;
        if (n <= 0)
            return 0;
        size_t sent = (size_t)n;
        while (idx < count && sent >= iov[idx].iov_len) {
            sent -= iov[idx].iov_len;
            ++idx;
        }
        if (idx < count && sent) {
            iov[idx].iov_base = (unsigned char *)iov[idx].iov_base + sent;
            iov[idx].iov_len -= sent;
        }
    }
    return 1;
}

static int receive_reply(uint32_t op, uint32_t magic, uint32_t version, void *out,
                         size_t capacity, size_t *received) {
    /* The helper sends a handle and its header in a single write. Receive
     * both in one read when possible. Only one request is outstanding here;
     * a short read is normal and an error reply need not contain a word. */
    struct { IWHeader header; uint32_t words[CA_LAYER_UPLOAD_BATCH_MAX]; } reply;
    _Static_assert(offsetof(__typeof__(reply), words) == sizeof(IWHeader), "packed handle reply");
    IWHeader h;
    if (op == OP_UPLOAD_BATCH && capacity > sizeof(reply.words))
        goto failed;
    long got;
    do {
        if (op == OP_UPLOAD_BATCH) {
            ca_iovec_t iov = {&reply, sizeof(h) + capacity};
            ca_msghdr_t msg = {.msg_iov = &iov, .msg_iovlen = 1};
            got = sys3(SYS_recvmsg, sock, &msg, 0);
        } else {
            got = sys3(SYS_read, sock, &reply, sizeof(h) + (capacity == 4 ? 4 : 0));
        }
    } while (got == -4);
    if (got <= 0)
        goto failed;
    if ((size_t)got < sizeof(h) && !transfer((char *)&reply + got, sizeof(h) - (size_t)got, 0))
        goto failed;
    h = reply.header;
    size_t buffered = (size_t)got > sizeof(h) ? (size_t)got - sizeof(h) : 0;
    if (h.magic != magic || h.version != version || h.op != op || h.flags || buffered > h.size)
        goto failed;
    if (h.status) {
        /* Read the helper's small UTF-8 diagnostic before close. Closing the
         * stream with unread data can reset the peer during its reply. Never
         * allocate or drain an unbounded error payload. */
        char diagnostic[256];
        if (h.size <= sizeof(diagnostic))
            (void)transfer(diagnostic, h.size - buffered, 0);
        goto failed;
    }
    if (h.size > capacity)
        goto failed;
    if (buffered)
        __builtin_memcpy(out, reply.words, buffered);
    if (h.size > buffered && !transfer((char *)out + buffered, h.size - buffered, 0))
        goto failed;
    *received = h.size;
    return 1;
failed:
    lose_socket();
    return 0;
}

static int request(uint32_t op, const void *prefix, size_t pre, const void *data, size_t bytes, void *out,
                   size_t capacity, size_t *received) {
    uint32_t magic = op <= IW_SYNC ? IW_MAGIC : IW_MAGIC2, version = op <= IW_SYNC ? 1 : 2;
    if (pre > IW_MAX_MESSAGE || bytes > IW_MAX_MESSAGE - pre || (!data && bytes) || (!out && capacity))
        return 0;
    IWHeader h = {magic, version, op, (uint32_t)(pre + bytes), 0, 0};
    ca_iovec_t iov[3] = {
        {&h, sizeof(h)},
        {(void *)prefix, pre},
        {(void *)data, bytes},
    };
    if (!send_iov(iov, 3)) {
        lose_socket();
        return 0;
    }
    return receive_reply(op, magic, version, out, capacity, received);
}

void ca_layer_disconnect(void) {
    if (scanout_ready) {
        size_t received;
        (void)request(IW_SCANOUT_DRAIN, NULL, 0, NULL, 0, NULL, 0, &received);
    }
    lose_socket();
}

int ca_layer_configure_scanout(uint32_t width, uint32_t height) {
    /* A receipt client attaching a real target also asks for the presenter
     * timeline when the helper offers it (scanout-timing-v1). */
    int timing = supports_timing && (width & CA_CONFIG_RECEIPTS_BIT) && height;
    uint32_t geom[] = {timing ? width | CA_CONFIG_TIMING_BIT : width, height, 80};
    size_t received;
    uint32_t caps = 0;
    int answered = request(14 /* SCANOUT_CONFIG */, geom, sizeof(geom), NULL, 0, &caps, 4, &received) &&
                   received == 4;
    timing_active = answered && timing;
    scanout_ready = answered && (caps & IW_AHARDWAREBUFFER);
    return scanout_ready;
}

static int has_feature(const char *identity, size_t size, const char *feature, size_t len) {
    for (size_t i = 0; i + len <= size; ++i) {
        if ((!i || identity[i - 1] == ' ') && (i + len == size || identity[i + len] == ' ') &&
            !__builtin_memcmp(identity + i, feature, len))
            return 1;
    }
    return 0;
}

int ca_layer_connect(const char *path) {
    if (sock >= 0)
        return connection_flags;
    const char *trace = ca_getenv("IOSWINE_CA_SCENE_TRACE");
    trace_uploads = trace && trace[0] == '1' && !trace[1];
    upload_count = upload_bytes = upload_ns = 0;
    struct {
        uint16_t family;
        char path[108];
    } addr = {.family = 1};
    if (!path || path[0] != '/')
        return 0;
    size_t n = 0;
    while (path[n] && n < sizeof(addr.path) - 1) {
        addr.path[n] = path[n];
        ++n;
    }
    if (path[n])
        return 0;
    sock = (int)sys3(SYS_socket, 1, 1 | 0x80000 /* SOCK_STREAM | CLOEXEC */, 0);
    if (sock < 0)
        return 0;
    const long tv[2] = {2, 0}; /* Linux SO_RCVTIMEO and SO_SNDTIMEO */
    char identity[1024];
    size_t received = 0;
    if (sys5(SYS_setsockopt, sock, 1, 20, tv, sizeof(tv)) ||
        sys5(SYS_setsockopt, sock, 1, 21, tv, sizeof(tv)) || sys3(SYS_connect, sock, &addr, 2 + n + 1) ||
        !request(IW_HELLO, NULL, 0, NULL, 0, identity, sizeof(identity), &received) || !received) {
        ca_layer_disconnect();
        return 0;
    }
    static const char batch[] = "upload-batch-v1", turned[] = "scene-half-turn-v1",
                      timing[] = "scanout-timing-v1", affine[] = "scene-affine-v1",
                      vibrant_over[] = "scene-vibrant-over-v1";
    supports_upload_batch = has_feature(identity, received, batch, sizeof(batch) - 1);
    supports_timing = has_feature(identity, received, timing, sizeof(timing) - 1);
    connection_flags = CA_LAYER_CONNECTED;
    if (has_feature(identity, received, turned, sizeof(turned) - 1))
        connection_flags |= CA_LAYER_TURNED_UV;
    if (has_feature(identity, received, affine, sizeof(affine) - 1))
        connection_flags |= CA_LAYER_AFFINE;
    if (has_feature(identity, received, vibrant_over, sizeof(vibrant_over) - 1))
        connection_flags |= CA_LAYER_VIBRANT_OVER;
    return connection_flags;
}

int ca_layer_upload(uint32_t w, uint32_t h, const void *pixels, uint32_t *handle) {
    uint32_t prefix[] = {80, w, h};
    size_t received;
    if (handle)
        *handle = 0;
    if (!w || !h || !pixels || !handle || w > IW_SCENE_MAX_DIM || h > IW_SCENE_MAX_DIM)
        return 0;
    size_t bytes = (size_t)w * h * 4;
    uint64_t start = trace_uploads ? clock_ns() : 0;
    int prof = CA_PROF_ENTER(CA_PROF_ST_UPLOAD);
    int ok = request(IW_TEXTURE, prefix, sizeof(prefix), pixels, bytes, handle, 4, &received) && received == 4 && *handle;
    CA_PROF_LEAVE(prof);
    CA_PROF_UPLOAD(bytes);
    if (ok && start) {
        uint64_t end = clock_ns();
        if (end >= start) {
            ++upload_count;
            upload_bytes += bytes;
            upload_ns += end - start;
        }
    }
    return ok;
}

int ca_layer_upload_batch(const ca_layer_upload_entry *entries, size_t count, uint32_t *handles) {
    if (!count || count > CA_LAYER_UPLOAD_BATCH_MAX || !handles)
        return 0;
    __builtin_memset(handles, 0, count * sizeof(*handles));
    if (!entries || sock < 0)
        return 0;
    uint32_t prefixes[CA_LAYER_UPLOAD_BATCH_MAX][4];
    size_t payload = sizeof(uint32_t), pixel_bytes = 0;
    for (size_t i = 0; i < count; ++i) {
        uint32_t w = entries[i].width, h = entries[i].height;
        if (!entries[i].pixels || !w || !h || w > IW_SCENE_MAX_DIM || h > IW_SCENE_MAX_DIM)
            return 0;
        size_t bytes = (size_t)w * h * 4;
        if (sizeof(prefixes[i]) + bytes > IW_MAX_MESSAGE - payload)
            return 0;
        prefixes[i][0] = 80;
        prefixes[i][1] = w;
        prefixes[i][2] = h;
        prefixes[i][3] = (uint32_t)bytes;
        payload += sizeof(prefixes[i]) + bytes;
        pixel_bytes += bytes;
    }
    uint32_t ids[CA_LAYER_UPLOAD_BATCH_MAX];
    if (supports_upload_batch) {
        uint32_t n = (uint32_t)count;
        IWHeader hdr = {IW_MAGIC2, 2, OP_UPLOAD_BATCH, (uint32_t)payload, 0, 0};
        ca_iovec_t iov[2 + 2 * CA_LAYER_UPLOAD_BATCH_MAX] = {{&hdr, sizeof(hdr)}, {&n, sizeof(n)}};
        for (size_t i = 0; i < count; ++i) {
            iov[2 + 2 * i] = (ca_iovec_t){prefixes[i], sizeof(prefixes[i])};
            iov[3 + 2 * i] = (ca_iovec_t){(void *)entries[i].pixels, prefixes[i][3]};
        }
        uint64_t start = trace_uploads ? clock_ns() : 0;
        size_t received;
        int prof = CA_PROF_ENTER(CA_PROF_ST_UPLOAD);
        int sent = send_iov(iov, 2 + count * 2) &&
                   receive_reply(OP_UPLOAD_BATCH, IW_MAGIC2, 2, ids, count * 4, &received) && received == count * 4;
        CA_PROF_LEAVE(prof);
        CA_PROF_UPLOAD(pixel_bytes);
        if (!sent)
            goto failed;
        if (start) {
            uint64_t end = clock_ns();
            if (end >= start) {
                ++upload_count;
                upload_bytes += pixel_bytes;
                upload_ns += end - start;
            }
        }
    } else {
        for (size_t i = 0; i < count; ++i)
            if (!ca_layer_upload(entries[i].width, entries[i].height, entries[i].pixels, &ids[i]))
                goto failed;
    }
    for (size_t i = 0; i < count; ++i) {
        if (!ids[i])
            goto failed;
        for (size_t j = 0; j < i; ++j)
            if (ids[j] == ids[i])
                goto failed;
    }
    __builtin_memcpy(handles, ids, count * 4);
    return 1;
failed:
    /* Session ownership also rolls back legacy handles already acknowledged. */
    lose_socket();
    return 0;
}

int ca_layer_release(uint32_t handle) {
    size_t received;
    return request(IW_RELEASE, &handle, sizeof(handle), NULL, 0, NULL, 0, &received);
}

/* Sweep independent immutable handles in wire order. Each op7 still gets its
 * own checked reply before the next scene. Bound outstanding replies so the
 * two ends of the stream cannot fill one another's send buffers. */
int ca_layer_release_many(const uint32_t *handles, size_t count) {
    if (!count)
        return 1;
    if (!handles)
        return 0;
    if (count == 1)
        return ca_layer_release(*handles);
    enum { WINDOW = 32 };
    struct { IWHeader header; uint32_t handle; } packets[WINDOW];
    _Static_assert(sizeof(packets[0]) == 28, "packed op7");
    IWHeader replies[WINDOW];
    const IWHeader request_header = {IW_MAGIC, 1, IW_RELEASE, 4, 0, 0};
    const IWHeader reply_header = {IW_MAGIC, 1, IW_RELEASE, 0, 0, 0};
    while (count) {
        size_t n = count < WINDOW ? count : WINDOW;
        for (size_t i = 0; i < n; ++i) {
            packets[i].header = request_header;
            packets[i].handle = handles[i];
        }
        if (!transfer(packets, n * sizeof(packets[0]), 1) || !transfer(replies, n * sizeof(replies[0]), 0))
            goto failed;
        for (size_t i = 0; i < n; ++i)
            if (__builtin_memcmp(&replies[i], &reply_header, sizeof(reply_header)))
                goto failed;
        handles += n;
        count -= n;
    }
    return 1;
failed:
    lose_socket();
    return 0;
}

int ca_layer_register_matrix(const float coeff[20], uint32_t *handle) {
    size_t received;
    uint32_t id = 0;
    if (handle)
        *handle = 0;
    if (!coeff || !handle)
        return 0;
    for (unsigned i = 0; i < 20; ++i)
        if (!__builtin_isfinite(coeff[i]))
            return 0;
    if (!request(IW_VIBRANT_MATRIX, coeff, 20 * sizeof(float), NULL, 0, &id, 4, &received) ||
        received != 4 || !id || id > IW_SCENE_MAX_MATRIX_HANDLE)
        return 0;
    *handle = id;
    return 1;
}

int ca_layer_register_material(const IWBackdropMaterial *mat, uint32_t *handle) {
    size_t received;
    uint32_t id = 0;
    if (handle)
        *handle = 0;
    if (!mat || !handle)
        return 0;
    const uint32_t allowed = IW_MAT_LUMA_CURVE | IW_MAT_SATURATE | IW_MAT_BRIGHTNESS;
    if (!mat->flags || (mat->flags & ~allowed))
        return 0;
    if (mat->flags & IW_MAT_LUMA_CURVE) {
        for (unsigned i = 0; i < 4; ++i)
            if (!(mat->luma_values[i] >= -4.0f && mat->luma_values[i] <= 4.0f))
                return 0;
        if (!(mat->luma_amount >= 0.0f && mat->luma_amount <= 1.0f))
            return 0;
    } else {
        for (unsigned i = 0; i < 4; ++i)
            if (mat->luma_values[i] != 0.0f)
                return 0;
        if (mat->luma_amount != 0.0f)
            return 0;
    }
    if (mat->flags & IW_MAT_SATURATE) {
        if (!(mat->saturation >= 0.0f && mat->saturation <= 4.0f))
            return 0;
    } else if (mat->saturation != 1.0f)
        return 0;
    if (mat->flags & IW_MAT_BRIGHTNESS) {
        if (!(mat->brightness >= -1.0f && mat->brightness <= 1.0f))
            return 0;
    } else if (mat->brightness != 0.0f)
        return 0;
    if (!request(IW_BACKDROP_MATERIAL, mat, sizeof(*mat), NULL, 0, &id, 4, &received) ||
        received != 4 || !id || id > IW_SCENE_MAX_MATERIAL_HANDLE)
        return 0;
    *handle = id;
    return 1;
}

int ca_layer_submit(const void *scene, size_t bytes, void *result, size_t result_bytes) {
    size_t received;
    if (timing_active && result_bytes == 4 && bytes >= sizeof(IWLayerScene)) {
        /* scanout-timing-v1: disposition, held | credits << 16, latch, cadence. */
        struct { uint32_t disposition, held; int64_t latch_ns, period_ns; } r;
        _Static_assert(sizeof(r) == 24, "op20 timing reply");
        int ok = request(IW_LAYER_SCENE, NULL, 0, scene, bytes, &r, sizeof(r), &received) && received == sizeof(r);
        if (!ok)
            return 0;
        __builtin_memcpy(result, &r.disposition, 4);
        ca_presenter_timing t = {r.latch_ns, r.period_ns, (int64_t)clock_ns(), r.held & 0xffff, r.held >> 16};
        /* This is the interval between submitted frames' latches, not an
         * independent vsync clock. When a busy app misses refreshes, using
         * its 30-40 ms frame intervals to pace a 60 Hz producer locks in
         * the slowdown. Keep the latch phase and use the nominal interval
         * until we see a refresh fast enough (allow 5% timing jitter). */
        if (t.period_ns < 4000000 || t.period_ns > CA_CAPTURE_INTERVAL_NS * 105 / 100)
            t.period_ns = 0;
        publish_timeline(&t);
        if (upload_count) {
            IWLayerScene header;
            __builtin_memcpy(&header, scene, sizeof(header));
            report_uploads(header.frame);
        }
        return 1;
    }
    int ok = request(IW_LAYER_SCENE, NULL, 0, scene, bytes, result, result_bytes, &received) && received == result_bytes;
    if (ok && upload_count && bytes >= sizeof(IWLayerScene)) {
        IWLayerScene header;
        __builtin_memcpy(&header, scene, sizeof(header));
        report_uploads(header.frame);
    }
    return ok;
}
