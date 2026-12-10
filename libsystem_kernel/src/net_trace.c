/* SPDX-License-Identifier: MIT
 * Opt-in per-socket network trace, see net_trace.h. Freestanding, no
 * allocation. A fixed table indexed by fd keeps per-socket counters; lines are
 * built on the stack and written with one write(2) each so that concurrent
 * threads never interleave inside a line. */
#include "net_trace.h"

#ifdef NET_TRACE_HOST
#include <stdlib.h>
#include <time.h>
#include <unistd.h>
static int host_write(const char *b, size_t n) { return (int)write(2, b, n); }
static uint64_t host_now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
}
static int (*g_write)(const char *, size_t) = host_write;
static uint64_t (*g_now)(void) = host_now;
static int out(const char *b, size_t n) { return g_write(b, n); }
#include <sys/ioctl.h>
#include <sys/socket.h>
static long k_getsockopt(int fd, int level, int name, void *v, unsigned *len) {
    socklen_t l = *len;
    int r = getsockopt(fd, level, name, v, &l);
    *len = l;
    return r < 0 ? -1 : 0;
}
static long k_ioctl(int fd, unsigned long req, int *v) { return ioctl(fd, req, v) < 0 ? -1 : 0; }
static uint64_t now_ms(void) { return g_now(); }
#else
#include "linux.h"
extern const char *lsk_getenv(const char *);
static int out(const char *b, size_t n) { return (int)sys_write(2, b, n); }
static long k_getsockopt(int fd, int level, int name, void *v, unsigned *len) {
    return sys5(SYS_getsockopt, fd, level, name, v, len);
}
static long k_ioctl(int fd, unsigned long req, int *v) { return sys3(SYS_ioctl, fd, req, v); }
static uint64_t now_ms(void) {
    long ts[2];
    if (sys3(SYS_clock_gettime, 7 /* CLOCK_BOOTTIME */, ts, 0) != 0) return 0;
    return (uint64_t)ts[0] * 1000ull + (uint64_t)ts[1] / 1000000ull;
}
#endif

int lsk_net_trace;

enum { NT_CAP = 4096, LINE = 512, BURST = 400, RATE_PER_S = 100, IO_REPORT_MS = 2000, STALL_MS = 5000,
       TICK_MS = 1000, MAX_ERR_LINES = 4 };

enum { P_NONE, P_TCP, P_UDP, P_UNIX_STREAM, P_UNIX_DGRAM, P_OTHER };
static const char *const k_proto[] = {"?", "tcp", "udp", "unix", "unixdg", "sock"};

struct nt_sock {
    unsigned open, proto, family, port, connecting, connected, stalled, errlines;
    uint8_t addr[16];
    char path[24];
    uint64_t t_open, t_connect, t_established, t_first_rx, t_last_rx, t_last_tx, t_report;
    uint64_t rx, tx, rx_reported, tx_reported;
    unsigned eagain_rx, eagain_tx, wake_r, wake_w, rx_eof;
    int err;
};
static struct nt_sock g_socks[NT_CAP];

static uint64_t g_bucket_t, g_next_tick;
static unsigned g_tokens = BURST, g_dropped, g_bucket_lock;

/* ---- formatting ---- */
struct line { char b[LINE]; size_t n; };
static void ps(struct line *l, const char *s) { while (s && *s && l->n + 2 < LINE) l->b[l->n++] = *s++; }
static void pc(struct line *l, char c) { if (l->n + 2 < LINE) l->b[l->n++] = c; }
static void pu(struct line *l, uint64_t v) {
    char d[20];
    unsigned k = 0;
    do { d[k++] = (char)('0' + v % 10); v /= 10; } while (v);
    while (k) pc(l, d[--k]);
}
static void pi(struct line *l, int64_t v) {
    if (v < 0) { pc(l, '-'); pu(l, (uint64_t)-v); } else pu(l, (uint64_t)v);
}
static void px(struct line *l, unsigned v, unsigned digits) {
    static const char hex[] = "0123456789abcdef";
    int started = 0;
    for (int s = (int)digits - 1; s >= 0; s--) {
        unsigned d = (v >> (s * 4)) & 0xf;
        if (d || started || s == 0) { pc(l, hex[d]); started = 1; }
    }
}
static void kv(struct line *l, const char *k, uint64_t v) { pc(l, ' '); ps(l, k); pc(l, '='); pu(l, v); }
static void ks(struct line *l, const char *k, const char *v) { pc(l, ' '); ps(l, k); pc(l, '='); ps(l, v); }

static const char *errname(int e) {
    switch (e) {
    case 0: return "0";
    case 1: return "EPERM";
    case 4: return "EINTR";
    case 9: return "EBADF";
    case 11: return "EAGAIN";
    case 13: return "EACCES";
    case 22: return "EINVAL";
    case 32: return "EPIPE";
    case 90: return "EMSGSIZE";
    case 97: return "EAFNOSUPPORT";
    case 98: return "EADDRINUSE";
    case 99: return "EADDRNOTAVAIL";
    case 100: return "ENETDOWN";
    case 101: return "ENETUNREACH";
    case 103: return "ECONNABORTED";
    case 104: return "ECONNRESET";
    case 106: return "EISCONN";
    case 107: return "ENOTCONN";
    case 110: return "ETIMEDOUT";
    case 111: return "ECONNREFUSED";
    case 113: return "EHOSTUNREACH";
    case 114: return "EALREADY";
    case 115: return "EINPROGRESS";
    default: return 0;
    }
}
static void kerr(struct line *l, const char *k, int e) {
    const char *n = errname(e);
    pc(l, ' '); ps(l, k); pc(l, '=');
    if (n) ps(l, n); else pi(l, e);
}

static void paddr(struct line *l, unsigned family, const uint8_t *a, unsigned port) {
    if (family == 2) {
        for (int i = 0; i < 4; i++) { if (i) pc(l, '.'); pu(l, a[i]); }
    } else if (family == 10) {
        if (!a[0] && !a[1] && !a[2] && !a[3] && !a[4] && !a[5] && !a[6] && !a[7] && !a[8] && !a[9] &&
            a[10] == 0xff && a[11] == 0xff) { /* v4-mapped */
            ps(l, "::ffff:");
            for (int i = 12; i < 16; i++) { if (i > 12) pc(l, '.'); pu(l, a[i]); }
        } else {
            pc(l, '[');
            for (int i = 0; i < 8; i++) { if (i) pc(l, ':'); px(l, (unsigned)a[2 * i] << 8 | a[2 * i + 1], 4); }
            pc(l, ']');
        }
    } else {
        ps(l, "?");
        return;
    }
    if (port) { pc(l, ':'); pu(l, port); }
}

static void begin(struct line *l, const char *ev, uint64_t t) {
    l->n = 0;
    ps(l, "[net] t=");
    pu(l, t);
    pc(l, ' ');
    ps(l, ev);
}
static void lock(unsigned *x) { while (__atomic_exchange_n(x, 1, __ATOMIC_ACQUIRE)) {} }
static void unlock(unsigned *x) { __atomic_store_n(x, 0, __ATOMIC_RELEASE); }

/* Token bucket: RATE_PER_S lines/s after a BURST. A dropped-line count is
 * reported on the next line that gets through. */
static void emit(struct line *l, uint64_t t, int essential) {
    lock(&g_bucket_lock);
    if (t > g_bucket_t) {
        uint64_t add = (t - g_bucket_t) * RATE_PER_S / 1000;
        if (add) {
            g_tokens = g_tokens + add > BURST ? BURST : (unsigned)(g_tokens + add);
            g_bucket_t = t;
        }
    }
    int ok = g_tokens > 0 || essential;
    if (g_tokens) g_tokens--;
    unsigned dropped = 0;
    if (ok) { dropped = g_dropped; g_dropped = 0; } else g_dropped++;
    unlock(&g_bucket_lock);
    if (!ok) return;
    if (dropped) kv(l, "dropped_before", dropped);
    l->b[l->n++] = '\n';
    out(l->b, l->n);
}

static void kernel_view(struct line *l, int fd, const struct nt_sock *s);
static struct nt_sock *sock(int fd) { return fd >= 0 && fd < NT_CAP ? &g_socks[fd] : 0; }

static void describe(struct line *l, int fd, const struct nt_sock *s) {
    kv(l, "fd", (uint64_t)fd);
    pc(l, ' ');
    ps(l, k_proto[s->proto < P_OTHER + 1 ? s->proto : P_OTHER]);
    if (s->family == 10 && (s->proto == P_TCP || s->proto == P_UDP)) pc(l, '6');
    if (s->port && (s->family == 2 || s->family == 10)) {
        ps(l, " dst=");
        paddr(l, s->family, s->addr, s->port);
    } else if (s->path[0]) {
        ks(l, "path", s->path);
    }
}

static void summary(struct line *l, const struct nt_sock *s, uint64_t t) {
    kv(l, "rx", s->rx);
    kv(l, "tx", s->tx);
    kv(l, "age_ms", t - s->t_open);
    if (s->t_first_rx) kv(l, "first_rx_ms", s->t_first_rx - (s->t_connect ? s->t_connect : s->t_open));
    if (s->t_last_rx) kv(l, "rx_idle_ms", t - s->t_last_rx);
    if (s->t_last_tx) kv(l, "tx_idle_ms", t - s->t_last_tx);
    kv(l, "eagain_r", s->eagain_rx);
    kv(l, "eagain_w", s->eagain_tx);
    kv(l, "wake_r", s->wake_r);
    kv(l, "wake_w", s->wake_w);
    if (s->rx_eof) kv(l, "eof", s->rx_eof);
    if (s->err) kerr(l, "err", s->err);
}

/* ---- entry points ---- */
static void init_once(void) {
#ifndef NET_TRACE_HOST
    static int done;
    if (done) return;
    done = 1;
    const char *e = lsk_getenv("IOSWINE_NET_TRACE");
    if (e && *e && *e != '0') __atomic_store_n(&lsk_net_trace, 1, __ATOMIC_RELEASE);
#endif
}
void lsk_net_trace_init(void) { init_once(); }

#ifdef NET_TRACE_HOST
void nt_host_init(int on, int (*write_fn)(const char *, size_t), uint64_t (*now)(void)) {
    for (unsigned i = 0; i < NT_CAP; i++) g_socks[i] = (struct nt_sock){0};
    g_write = write_fn ? write_fn : host_write;
    g_now = now ? now : host_now;
    g_tokens = BURST;
    g_dropped = 0;
    g_bucket_t = g_next_tick = 0;
    lsk_net_trace = on;
}
#endif

static unsigned proto_of(int ldomain, int ltype, int proto) {
    int t = ltype & 0xf;
    if (ldomain == 1) return t == 1 ? P_UNIX_STREAM : P_UNIX_DGRAM;
    if (ldomain == 2 || ldomain == 10) {
        if (t == 1 && (proto == 0 || proto == 6)) return P_TCP;
        if (t == 2 && (proto == 0 || proto == 17)) return P_UDP;
    }
    return P_OTHER;
}

static void open_slot(struct nt_sock *s, unsigned proto, unsigned family, uint64_t t) {
    *s = (struct nt_sock){0};
    s->proto = proto;
    s->family = family;
    s->t_open = t;
    s->t_report = t;
    __atomic_store_n(&s->open, 1, __ATOMIC_RELEASE);
}

void nt_socket(int fd, int ldomain, int ltype, int proto) {
    struct nt_sock *s = sock(fd);
    if (!s || !nt_on()) return;
    unsigned p = proto_of(ldomain, ltype, proto);
    uint64_t t = now_ms();
    open_slot(s, p, (unsigned)ldomain, t);
    if (p == P_UNIX_STREAM || p == P_UNIX_DGRAM) return; /* only reported on connect */
    struct line l;
    begin(&l, "socket", t);
    describe(&l, fd, s);
    emit(&l, t, 0);
}

void nt_accept(int lfd, int fd) {
    struct nt_sock *s = sock(fd), *ls = sock(lfd);
    if (!s || !nt_on()) return;
    uint64_t t = now_ms();
    open_slot(s, ls && ls->open ? ls->proto : P_OTHER, ls ? ls->family : 0, t);
    s->connected = 1;
    s->t_connect = s->t_established = t;
    if (s->proto == P_UNIX_STREAM) return;
    struct line l;
    begin(&l, "accept", t);
    describe(&l, fd, s);
    kv(&l, "listener", (uint64_t)lfd);
    emit(&l, t, 0);
}

static void set_peer(struct nt_sock *s, const uint8_t *a, unsigned len) {
    unsigned family = len >= 2 ? (unsigned)(a[0] | a[1] << 8) : 0;
    if (family == 2 && len >= 8) {
        s->family = 2;
        s->port = (unsigned)a[2] << 8 | a[3];
        __builtin_memcpy(s->addr, a + 4, 4);
    } else if (family == 10 && len >= 24) {
        s->family = 10;
        s->port = (unsigned)a[2] << 8 | a[3];
        __builtin_memcpy(s->addr, a + 8, 16);
    } else if (family == 1 && len > 2) {
        unsigned i = 0, off = a[2] ? 2 : 3; /* abstract names start with NUL */
        if (!a[2]) s->path[i++] = '@';
        while (off < len && a[off] && i + 1 < sizeof(s->path)) s->path[i++] = (char)a[off++];
        s->path[i] = 0;
    }
}

void nt_connect(int fd, const void *laddr, unsigned len, long ret, uint64_t us) {
    struct nt_sock *s = sock(fd);
    if (!s || !nt_on()) return;
    uint64_t t = now_ms();
    if (!__atomic_load_n(&s->open, __ATOMIC_ACQUIRE)) open_slot(s, P_OTHER, 0, t);
    if (laddr) set_peer(s, laddr, len);
    if (s->proto == P_OTHER && (s->family == 2 || s->family == 10)) s->proto = P_TCP;
    s->t_connect = t;
    if (ret == 0) {
        s->connected = 1;
        s->t_established = t;
    } else if (ret == -115 /* EINPROGRESS */ || ret == -11) {
        s->connecting = 1;
    } else {
        s->err = (int)-ret;
    }
    struct line l;
    begin(&l, "connect", t);
    describe(&l, fd, s);
    kerr(&l, "rc", ret < 0 ? (int)-ret : 0);
    kv(&l, "us", us);
    emit(&l, t, 1);
}

void nt_note(int fd, const char *what, long a, long b) {
    if (!nt_on()) return;
    int kq = what[0] == 'k' && what[1] == 'q';
    if (kq) {
        /* Knote notes only for traced sockets that have not received data yet
         * (connect and first-reply diagnosis), rate limited. */
        struct nt_sock *s = sock(fd);
        if (!s || !__atomic_load_n(&s->open, __ATOMIC_ACQUIRE) || s->rx ||
            (s->proto != P_TCP && s->proto != P_UDP))
            return;
    }
    uint64_t t = now_ms();
    struct line l;
    begin(&l, "note", t);
    kv(&l, "fd", (uint64_t)(fd < 0 ? 0 : fd));
    ks(&l, "what", what);
    pc(&l, ' '); ps(&l, "a="); pi(&l, a);
    pc(&l, ' '); ps(&l, "b="); pi(&l, b);
    emit(&l, t, !kq);
}

static void established(int fd, struct nt_sock *s, uint64_t t, int err) {
    if (!s->connecting) return;
    s->connecting = 0;
    struct line l;
    if (err) {
        s->err = err;
        begin(&l, "connect-fail", t);
    } else {
        s->connected = 1;
        s->t_established = t;
        begin(&l, "established", t);
    }
    describe(&l, fd, s);
    kv(&l, "ms", t - s->t_connect);
    if (err) kerr(&l, "err", err);
    emit(&l, t, 1);
}

void nt_soerror(int fd, int err) {
    struct nt_sock *s = sock(fd);
    if (!s || !nt_on() || !__atomic_load_n(&s->open, __ATOMIC_ACQUIRE)) return;
    established(fd, s, now_ms(), err);
}

void nt_io(int fd, int dir, long ret, const void *to, unsigned tolen) {
    struct nt_sock *s = sock(fd);
    if (!s || !nt_on() || !__atomic_load_n(&s->open, __ATOMIC_ACQUIRE)) return;
    if (s->proto == P_UNIX_STREAM || s->proto == P_UNIX_DGRAM) return;
    uint64_t t = now_ms();
    if (ret > 0) {
        if (s->connecting) established(fd, s, t, 0);
        if (dir) {
            __atomic_add_fetch(&s->tx, (uint64_t)ret, __ATOMIC_RELAXED);
            s->t_last_tx = t;
            if (to && !s->port) set_peer(s, to, tolen);
        } else {
            __atomic_add_fetch(&s->rx, (uint64_t)ret, __ATOMIC_RELAXED);
            if (!s->t_first_rx) s->t_first_rx = t;
            s->t_last_rx = t;
            s->stalled = 0;
        }
    } else if (ret == -11) {
        __atomic_add_fetch(dir ? &s->eagain_tx : &s->eagain_rx, 1, __ATOMIC_RELAXED);
    } else if (ret == 0 && !dir) {
        s->rx_eof++;
        if (s->rx_eof == 1) {
            struct line l;
            begin(&l, "eof", t);
            describe(&l, fd, s);
            summary(&l, s, t);
            emit(&l, t, 0);
        }
    } else if (ret < 0) {
        int e = (int)-ret;
        if (s->connecting && e != 4) established(fd, s, t, e);
        s->err = e;
        if (s->errlines < MAX_ERR_LINES && e != 4) {
            s->errlines++;
            struct line l;
            begin(&l, dir ? "send-error" : "recv-error", t);
            describe(&l, fd, s);
            kerr(&l, "err", e);
            emit(&l, t, 1);
        }
    }
    if (t - s->t_report >= IO_REPORT_MS && (s->rx != s->rx_reported || s->tx != s->tx_reported)) {
        s->t_report = t;
        struct line l;
        begin(&l, "io", t);
        describe(&l, fd, s);
        kv(&l, "drx", s->rx - s->rx_reported);
        kv(&l, "dtx", s->tx - s->tx_reported);
        summary(&l, s, t);
        s->rx_reported = s->rx;
        s->tx_reported = s->tx;
        emit(&l, t, 0);
    }
    nt_tick();
}

void nt_wake(int fd, int filter, int eof, uint32_t fflags) {
    struct nt_sock *s = sock(fd);
    if (!s || !nt_on() || !__atomic_load_n(&s->open, __ATOMIC_ACQUIRE)) return;
    if (filter == -1) __atomic_add_fetch(&s->wake_r, 1, __ATOMIC_RELAXED);
    else if (filter == -2) __atomic_add_fetch(&s->wake_w, 1, __ATOMIC_RELAXED);
    if (eof && fflags && !s->err) {
        uint64_t t = now_ms();
        s->err = (int)fflags; /* Darwin errno from EV_EOF fflags */
        struct line l;
        begin(&l, "eof-error", t);
        describe(&l, fd, s);
        pc(&l, ' '); ps(&l, "darwin_err="); pu(&l, fflags);
        emit(&l, t, 1);
    }
}

void nt_close(int fd) {
    struct nt_sock *s = sock(fd);
    if (!s || !nt_on() || !__atomic_exchange_n(&s->open, 0, __ATOMIC_ACQ_REL)) return;
    if ((s->proto == P_UNIX_STREAM || s->proto == P_UNIX_DGRAM) && !s->t_connect) return;
    uint64_t t = now_ms();
    struct line l;
    begin(&l, "close", t);
    describe(&l, fd, s);
    if (s->connecting) ks(&l, "state", "connecting");
    summary(&l, s, t);
    if ((s->proto == P_TCP || s->proto == P_UDP) && (s->connecting || (!s->rx && s->tx))) kernel_view(&l, fd, s);
    emit(&l, t, 1);
}

void nt_dns(const char *via, const char *name, unsigned qtype, unsigned n, const uint8_t (*addrs)[16],
            const uint8_t *alen, int err, uint64_t ms) {
    if (!nt_on()) return;
    uint64_t t = now_ms();
    struct line l;
    begin(&l, "dns", t);
    ks(&l, "via", via);
    ks(&l, "name", name);
    ks(&l, "type", qtype == 1 ? "A" : qtype == 28 ? "AAAA" : "any");
    kv(&l, "n", n);
    pc(&l, ' '); ps(&l, "err="); pi(&l, err);
    kv(&l, "ms", ms);
    for (unsigned i = 0; i < n && i < 3; i++) {
        ps(&l, i ? "," : " addr=");
        paddr(&l, alen[i] == 4 ? 2 : 10, addrs[i], 0);
    }
    emit(&l, t, 1);
}

/* What the kernel says about a stalled socket: whether the problem is on the
 * wire (SYN_SENT, retransmissions, nothing queued) or in delivery to the
 * application (bytes already queued for reading, connect long completed). */
static void kernel_view(struct line *l, int fd, const struct nt_sock *s) {
    int inq = 0, outq = 0;
    if (!k_ioctl(fd, 0x541B /* FIONREAD */, &inq)) kv(l, "k_inq", (uint64_t)(inq < 0 ? 0 : inq));
    if (s->proto != P_TCP) return;
    if (!k_ioctl(fd, 0x5411 /* TIOCOUTQ */, &outq)) kv(l, "k_outq", (uint64_t)(outq < 0 ? 0 : outq));
    uint8_t info[104] = {0};
    unsigned len = sizeof(info);
    if (k_getsockopt(fd, 6, 11 /* TCP_INFO */, info, &len) || len < 104) return;
    static const char *const states[] = {"?", "ESTABLISHED", "SYN_SENT", "SYN_RECV", "FIN_WAIT1", "FIN_WAIT2",
                                         "TIME_WAIT", "CLOSE", "CLOSE_WAIT", "LAST_ACK", "LISTEN", "CLOSING"};
    uint32_t w[26];
    __builtin_memcpy(w, info, sizeof(w));
    ks(l, "k_state", info[0] < 12 ? states[info[0]] : "?");
    kv(l, "k_retx", w[25]);  /* tcpi_total_retrans */
    kv(l, "k_unacked", w[6]);
    kv(l, "k_rtt_ms", w[17] / 1000);
    kv(l, "k_last_rx_ms", w[13]); /* tcpi_last_data_recv */
}

/* Sockets that sent data and have heard nothing for STALL_MS: the request
 * is waiting on the network or on a lost readiness event. One line per idle
 * period; a later receive re-arms it. */
void nt_tick(void) {
    if (!nt_on()) return;
    uint64_t t = now_ms();
    uint64_t due = __atomic_load_n(&g_next_tick, __ATOMIC_RELAXED);
    if (t < due || !__atomic_compare_exchange_n(&g_next_tick, &due, t + TICK_MS, 0, __ATOMIC_RELAXED,
                                                __ATOMIC_RELAXED))
        return;
    for (int fd = 0; fd < NT_CAP; fd++) {
        struct nt_sock *s = &g_socks[fd];
        if (!__atomic_load_n(&s->open, __ATOMIC_ACQUIRE) || s->stalled) continue;
        if (s->proto != P_TCP && s->proto != P_UDP) continue;
        uint64_t since_tx = s->t_last_tx ? t - s->t_last_tx : 0;
        int waiting_connect = s->connecting && t - s->t_connect >= STALL_MS;
        int waiting_reply = s->t_last_tx && s->t_last_tx >= s->t_last_rx && since_tx >= STALL_MS;
        if (!waiting_connect && !waiting_reply) continue;
        s->stalled = 1;
        struct line l;
        begin(&l, "stall", t);
        describe(&l, fd, s);
        ks(&l, "waiting", waiting_connect ? "connect" : "reply");
        summary(&l, s, t);
        kernel_view(&l, fd, s);
        emit(&l, t, 1);
    }
}
