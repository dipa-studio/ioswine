/* Darwin BSD socket ABI, fast sendmsg/recvmsg(+_x), and socket option translation. */
#include "linux.h"
#include "lsk_klock.h"
#include "bsd_io.h"
#include "errno.h"
#include "necp.h"
#include "net_trace.h"
#include <stddef.h>
#include <stdint.h>

typedef int64_t ssize_t;

static long socket_result(long r) {
    if (r >= 0) return r;
    set_errno(linux_to_darwin_errno(r));
    return -1;
}

static long socket_int(int fd, int name) {
    int value;
    unsigned size = sizeof(value);
    long r = sys5(SYS_getsockopt, fd, 1 /* SOL_SOCKET */, name, &value, &size);
    return r < 0 ? r : value;
}

static long socket_arg_errno(int fd, long error) {
    long type = socket_int(fd, 3 /* SO_TYPE: do not clear SO_ERROR */);
    return type < 0 ? type : error;
}

static int socket_arg_error(int fd, long error) {
    return (int)socket_result(socket_arg_errno(fd, error));
}

static int pin_socket(int fd) {
    /* A dup followed by close on a regular file can drop POSIX record locks. */
    long type = socket_int(fd, 3 /* SO_TYPE */);
    return type < 0 ? (int)type : (int)sys3(SYS_fcntl, fd, 1030 /* F_DUPFD_CLOEXEC */, 0);
}

/* A short guest buffer receives a prefix, including a one-byte sa_len.
 * Convert the local copy first and always report the full address length. */
static long copy_socket_name(void *dst, unsigned *len, unsigned capacity, uint8_t addr[128], unsigned actual) {
    unsigned n = capacity < actual ? capacity : actual;
    if (n > 128) n = 128;
    linux_to_darwin_sockaddr(addr, actual, addr);
    long r = lsk_copy_bytes(dst, addr, n);
    return r < 0 ? r : lsk_copy_bytes(len, &actual, sizeof(actual));
}

/* A recycled fd is not a socket identity. SO_COOKIE is shared by dup and by
 * descriptors passed through SCM_RIGHTS in this process. Keep no socket alive;
 * only look for live aliases when the table needs a slot. */
static struct { uint64_t cookie; int hint; } nosigpipe[4096]; /* capacity is independent of fd number */
static unsigned nosigpipe_used;
static int nosigpipe_lock;

/* Lock-free per-fd socket metadata and epoch-validated SO_NOSIGPIPE cache.
 * Populated on socket()/socketpair()/accept() (and lazily on cache miss via
 * ABA-safe CAS), invalidated on close()/dup2()/dup()/SCM_RIGHTS/open/pipe.
 * Every SO_NOSIGPIPE toggle bumps nosigpipe_epoch so aliases via dup/SCM_RIGHTS
 * automatically refresh against the authoritative SO_COOKIE table on next send. */
enum {
    SOCK_FD_CACHE_CAP   = 4096,
    SOCK_STATE_UNKNOWN  = 0,
    SOCK_STATE_NONSOCK  = 1,
    SOCK_STATE_SOCK     = 2,
    SOCK_NOSIG_UNKNOWN  = 0,
    SOCK_NOSIG_OFF      = 1,
    SOCK_NOSIG_ON       = 2,
    SOCK_DOMAIN_UNKNOWN = 63,  /* 6 bits: 0..62 valid */
    SOCK_TYPE_UNKNOWN   = 15,  /* 4 bits: 0..14 valid */
    SOCK_PROTO_UNKNOWN  = 511, /* 9 bits: 0..510 valid */

    SOCK_STATE_SHIFT    = 0,
    SOCK_NOSIG_SHIFT    = 2,
    SOCK_DOMAIN_SHIFT   = 4,
    SOCK_TYPE_SHIFT     = 10,
    SOCK_PROTO_SHIFT    = 14,
    SOCK_EPOCH_SHIFT    = 23,
    SOCK_SEQ_SHIFT      = 44,
};

#define SOCK_STATE_MASK     UINT64_C(0x3)
#define SOCK_NOSIG_MASK     UINT64_C(0x3)
#define SOCK_DOMAIN_MASK    UINT64_C(0x3f)
#define SOCK_TYPE_MASK      UINT64_C(0xf)
#define SOCK_PROTO_MASK     UINT64_C(0x1ff)
#define SOCK_EPOCH_MASK     UINT64_C(0x1fffff)
#define SOCK_SEQ_MASK       UINT64_C(0xfffff)

static uint64_t sock_fd_table[SOCK_FD_CACHE_CAP];
static uint64_t nosigpipe_epoch = 1;
int lsk_kevent_take_sock_error(int fd); /* kevent.c */
long lsk_kevent_owed_recv_error(int fd, long ret);

/* Darwin TCP_CONNECTIONTIMEOUT bounds connection setup only (XNU
 * tcp_ctloutput -> t_keepinit for SYN_SENT/SYN_RECEIVED). Linux has no such
 * option: TCP_USER_TIMEOUT also bounds SYN retransmission, but it keeps
 * aborting an established stream whose sent data stays unacknowledged (a
 * paused or zero-window peer) after the same deadline. It is therefore set
 * only while the socket is still connecting and cleared on the first send
 * once the handshake is over. The requested seconds are kept per fd for
 * getsockopt. */
static uint32_t sock_cto_secs[SOCK_FD_CACHE_CAP];
static uint8_t sock_cto_armed[SOCK_FD_CACHE_CAP];

static int sock_tcp_connecting(int fd) {
    uint8_t info[8] = {0};
    unsigned len = sizeof(info);
    if (sys5(SYS_getsockopt, fd, 6, 11 /* TCP_INFO */, info, &len) < 0 || len < 1) return 0;
    return info[0] == 2 /* SYN_SENT */ || info[0] == 3 /* SYN_RECV */ || info[0] == 7 /* CLOSE */;
}

static void sock_cto_settle_slow(int fd) {
    if (sock_tcp_connecting(fd)) return;
    int zero = 0;
    sys5(SYS_setsockopt, fd, 6, 18 /* TCP_USER_TIMEOUT */, &zero, sizeof(zero));
    __atomic_store_n(&sock_cto_armed[fd], 0, __ATOMIC_RELEASE);
}

static inline void sock_cto_settle(int fd) {
    if (fd >= 0 && fd < SOCK_FD_CACHE_CAP && __atomic_load_n(&sock_cto_armed[fd], __ATOMIC_ACQUIRE))
        sock_cto_settle_slow(fd);
}

static inline uint64_t sock_meta_pack(unsigned state, unsigned nosig, unsigned domain,
                                      unsigned type, unsigned proto, uint64_t epoch, uint64_t seq) {
    return ((uint64_t)(state & SOCK_STATE_MASK) << SOCK_STATE_SHIFT) |
           ((uint64_t)(nosig & SOCK_NOSIG_MASK) << SOCK_NOSIG_SHIFT) |
           ((uint64_t)(domain & SOCK_DOMAIN_MASK) << SOCK_DOMAIN_SHIFT) |
           ((uint64_t)(type & SOCK_TYPE_MASK) << SOCK_TYPE_SHIFT) |
           ((uint64_t)(proto & SOCK_PROTO_MASK) << SOCK_PROTO_SHIFT) |
           ((epoch & SOCK_EPOCH_MASK) << SOCK_EPOCH_SHIFT) |
           ((seq & SOCK_SEQ_MASK) << SOCK_SEQ_SHIFT);
}

static inline unsigned sock_meta_state(uint64_t m)  { return (unsigned)((m >> SOCK_STATE_SHIFT) & SOCK_STATE_MASK); }
static inline unsigned sock_meta_nosig(uint64_t m)  { return (unsigned)((m >> SOCK_NOSIG_SHIFT) & SOCK_NOSIG_MASK); }
static inline unsigned sock_meta_domain(uint64_t m) { return (unsigned)((m >> SOCK_DOMAIN_SHIFT) & SOCK_DOMAIN_MASK); }
static inline unsigned sock_meta_type(uint64_t m)   { return (unsigned)((m >> SOCK_TYPE_SHIFT) & SOCK_TYPE_MASK); }
static inline unsigned sock_meta_proto(uint64_t m)  { return (unsigned)((m >> SOCK_PROTO_SHIFT) & SOCK_PROTO_MASK); }
static inline uint64_t sock_meta_epoch(uint64_t m)  { return (m >> SOCK_EPOCH_SHIFT) & SOCK_EPOCH_MASK; }
static inline uint64_t sock_meta_seq(uint64_t m)    { return (m >> SOCK_SEQ_SHIFT) & SOCK_SEQ_MASK; }

static inline uint64_t sock_fd_load(int fd) {
    if (fd < 0 || fd >= SOCK_FD_CACHE_CAP) return 0;
    return __atomic_load_n(&sock_fd_table[fd], __ATOMIC_ACQUIRE);
}

void lsk_sock_fd_invalidate(int fd) {
    if (nt_on()) nt_close(fd);
    if (fd < 0 || fd >= SOCK_FD_CACHE_CAP) return;
    __atomic_store_n(&sock_cto_armed[fd], 0, __ATOMIC_RELEASE);
    __atomic_store_n(&sock_cto_secs[fd], 0, __ATOMIC_RELEASE);
    uint64_t old = __atomic_load_n(&sock_fd_table[fd], __ATOMIC_RELAXED);
    for (;;) {
        uint64_t next_seq = (sock_meta_seq(old) + 1) & SOCK_SEQ_MASK;
        uint64_t cleared = sock_meta_pack(SOCK_STATE_UNKNOWN, SOCK_NOSIG_UNKNOWN,
                                          SOCK_DOMAIN_UNKNOWN, SOCK_TYPE_UNKNOWN,
                                          SOCK_PROTO_UNKNOWN, 0, next_seq);
        if (__atomic_compare_exchange_n(&sock_fd_table[fd], &old, cleared, 1,
                                        __ATOMIC_RELEASE, __ATOMIC_RELAXED))
            return;
    }
}

void lsk_sock_fd_mark_nonsock(int fd) {
    if (fd < 0 || fd >= SOCK_FD_CACHE_CAP) return;
    uint64_t old = __atomic_load_n(&sock_fd_table[fd], __ATOMIC_RELAXED);
    for (;;) {
        uint64_t next_seq = (sock_meta_seq(old) + 1) & SOCK_SEQ_MASK;
        uint64_t val = sock_meta_pack(SOCK_STATE_NONSOCK, SOCK_NOSIG_UNKNOWN,
                                      SOCK_DOMAIN_UNKNOWN, SOCK_TYPE_UNKNOWN,
                                      SOCK_PROTO_UNKNOWN, 0, next_seq);
        if (__atomic_compare_exchange_n(&sock_fd_table[fd], &old, val, 1,
                                        __ATOMIC_RELEASE, __ATOMIC_RELAXED))
            return;
    }
}

static int default_socket_proto(int ldomain, int ltype, int protocol) {
    if (protocol != 0) return protocol;
    if (ldomain == 2 /* AF_INET */ || ldomain == 10 /* AF_INET6 */) {
        if (ltype == 1 /* SOCK_STREAM */) return 6 /* IPPROTO_TCP */;
        if (ltype == 2 /* SOCK_DGRAM */)  return 17 /* IPPROTO_UDP */;
    } else if (ldomain == 1 /* AF_UNIX */) {
        return 0;
    }
    return SOCK_PROTO_UNKNOWN;
}

static void sock_fd_set_socket(int fd, int ldomain, int ltype, int protocol) {
    if (fd < 0 || fd >= SOCK_FD_CACHE_CAP) return;
    int base_type = ltype & 0xf;
    unsigned dom = (ldomain >= 0 && ldomain < SOCK_DOMAIN_UNKNOWN) ? (unsigned)ldomain : SOCK_DOMAIN_UNKNOWN;
    unsigned typ = (base_type >= 0 && base_type < SOCK_TYPE_UNKNOWN) ? (unsigned)base_type : SOCK_TYPE_UNKNOWN;
    int resolved = default_socket_proto(ldomain, base_type, protocol);
    unsigned pro = (resolved >= 0 && resolved < SOCK_PROTO_UNKNOWN) ? (unsigned)resolved : SOCK_PROTO_UNKNOWN;
    uint64_t epoch = __atomic_load_n(&nosigpipe_epoch, __ATOMIC_ACQUIRE);
    uint64_t old = __atomic_load_n(&sock_fd_table[fd], __ATOMIC_RELAXED);
    for (;;) {
        uint64_t next_seq = (sock_meta_seq(old) + 1) & SOCK_SEQ_MASK;
        uint64_t val = sock_meta_pack(SOCK_STATE_SOCK, SOCK_NOSIG_OFF, dom, typ, pro, epoch, next_seq);
        if (__atomic_compare_exchange_n(&sock_fd_table[fd], &old, val, 1,
                                        __ATOMIC_RELEASE, __ATOMIC_RELAXED))
            return;
    }
}

static void sock_fd_copy_from_listener(int listen_fd, int child_fd) {
    if (child_fd < 0 || child_fd >= SOCK_FD_CACHE_CAP) return;
    uint64_t lm = sock_fd_load(listen_fd);
    if (sock_meta_state(lm) != SOCK_STATE_SOCK) {
        lsk_sock_fd_invalidate(child_fd);
        return;
    }
    unsigned dom = sock_meta_domain(lm);
    unsigned typ = sock_meta_type(lm);
    unsigned pro = sock_meta_proto(lm);
    uint64_t epoch = __atomic_load_n(&nosigpipe_epoch, __ATOMIC_ACQUIRE);
    uint64_t old = __atomic_load_n(&sock_fd_table[child_fd], __ATOMIC_RELAXED);
    for (;;) {
        uint64_t next_seq = (sock_meta_seq(old) + 1) & SOCK_SEQ_MASK;
        uint64_t val = sock_meta_pack(SOCK_STATE_SOCK, SOCK_NOSIG_OFF, dom, typ, pro, epoch, next_seq);
        if (__atomic_compare_exchange_n(&sock_fd_table[child_fd], &old, val, 1,
                                        __ATOMIC_RELEASE, __ATOMIC_RELAXED))
            return;
    }
}

static void sock_fd_cas_nonsock(int fd, uint64_t expected) {
    if (fd < 0 || fd >= SOCK_FD_CACHE_CAP) return;
    uint64_t val = sock_meta_pack(SOCK_STATE_NONSOCK, SOCK_NOSIG_UNKNOWN,
                                  SOCK_DOMAIN_UNKNOWN, SOCK_TYPE_UNKNOWN,
                                  SOCK_PROTO_UNKNOWN, 0, sock_meta_seq(expected));
    __atomic_compare_exchange_n(&sock_fd_table[fd], &expected, val, 0,
                                __ATOMIC_RELEASE, __ATOMIC_RELAXED);
}

static void sock_fd_cas_merge(int fd, uint64_t expected, int dom_in, int typ_in,
                              int pro_in, int nosig_in, uint64_t epoch_in) {
    if (fd < 0 || fd >= SOCK_FD_CACHE_CAP) return;
    unsigned st = sock_meta_state(expected);
    unsigned dom = st == SOCK_STATE_SOCK ? sock_meta_domain(expected) : SOCK_DOMAIN_UNKNOWN;
    unsigned typ = st == SOCK_STATE_SOCK ? sock_meta_type(expected) : SOCK_TYPE_UNKNOWN;
    unsigned pro = st == SOCK_STATE_SOCK ? sock_meta_proto(expected) : SOCK_PROTO_UNKNOWN;
    unsigned nosig = st == SOCK_STATE_SOCK ? sock_meta_nosig(expected) : SOCK_NOSIG_UNKNOWN;
    uint64_t epoch = st == SOCK_STATE_SOCK ? sock_meta_epoch(expected) : 0;
    if (dom_in >= 0 && dom_in < SOCK_DOMAIN_UNKNOWN) dom = (unsigned)dom_in;
    if (typ_in >= 0 && typ_in < SOCK_TYPE_UNKNOWN) typ = (unsigned)typ_in;
    if (pro_in >= 0 && pro_in < SOCK_PROTO_UNKNOWN) pro = (unsigned)pro_in;
    if (nosig_in > 0) {
        nosig = (unsigned)nosig_in;
        epoch = epoch_in;
    }
    uint64_t updated = sock_meta_pack(SOCK_STATE_SOCK, nosig, dom, typ, pro, epoch, sock_meta_seq(expected));
    __atomic_compare_exchange_n(&sock_fd_table[fd], &expected, updated, 0,
                                __ATOMIC_RELEASE, __ATOMIC_RELAXED);
}

static long socket_cached_int(int cache_fd, int io_fd, int name) {
    uint64_t old = sock_fd_load(cache_fd);
    if (sock_meta_state(old) == SOCK_STATE_SOCK) {
        if (name == 39 /* SO_DOMAIN */ && sock_meta_domain(old) != SOCK_DOMAIN_UNKNOWN)
            return (long)sock_meta_domain(old);
        if (name == 3 /* SO_TYPE */ && sock_meta_type(old) != SOCK_TYPE_UNKNOWN)
            return (long)sock_meta_type(old);
        if (name == 38 /* SO_PROTOCOL */ && sock_meta_proto(old) != SOCK_PROTO_UNKNOWN)
            return (long)sock_meta_proto(old);
    }
    long v = socket_int(io_fd, name);
    if (v >= 0 && cache_fd >= 0 && cache_fd < SOCK_FD_CACHE_CAP) {
        sock_fd_cas_merge(cache_fd, old,
                          name == 39 ? (int)v : -1,
                          name == 3 ? (int)v : -1,
                          name == 38 ? (int)v : -1,
                          0, 0);
    }
    return v;
}

static int nosigpipe_lookup(uint64_t cookie) {
    unsigned used = __atomic_load_n(&nosigpipe_used, __ATOMIC_ACQUIRE);
    for (unsigned i = 0; i < used; i++)
        if (__atomic_load_n(&nosigpipe[i].cookie, __ATOMIC_ACQUIRE) == cookie) return 1;
    return 0;
}

static long nosigpipe_set(int fd, int on) {
    uint64_t old_meta = sock_fd_load(fd);
    uint64_t cookie;
    long r = lsk_socket_cookie(fd, &cookie);
    if (r < 0) return r;
    lsk_kenter();
    while (__atomic_exchange_n(&nosigpipe_lock, 1, __ATOMIC_ACQUIRE))
        sys4(SYS_futex, &nosigpipe_lock, FUTEX_WAIT_PRIVATE, 1, 0);
    const unsigned limit = sizeof(nosigpipe) / sizeof(nosigpipe[0]);
    unsigned used = __atomic_load_n(&nosigpipe_used, __ATOMIC_RELAXED), slot = used;
    for (unsigned i = 0; i < used; i++) {
        uint64_t existing = __atomic_load_n(&nosigpipe[i].cookie, __ATOMIC_RELAXED);
        if (existing == cookie) { slot = i; break; }
        if (!existing) slot = i;
    }
    if (on && slot == limit) {
        for (unsigned i = 0; i < used; i++) {
            uint64_t existing = __atomic_load_n(&nosigpipe[i].cookie, __ATOMIC_RELAXED);
            r = lsk_socket_cookie_is_open(nosigpipe[i].hint, existing);
            if (r <= 0) { slot = i; break; }
        }
        if (slot == limit) r = -105 /* ENOBUFS */;
    }
    if (r >= 0 && (on || slot < used)) {
        nosigpipe[slot].hint = fd;
        __atomic_store_n(&nosigpipe[slot].cookie, on ? cookie : 0, __ATOMIC_RELEASE);
        if (slot == used) __atomic_store_n(&nosigpipe_used, used + 1, __ATOMIC_RELEASE);
        uint64_t next_epoch = (__atomic_load_n(&nosigpipe_epoch, __ATOMIC_RELAXED) + 1) & SOCK_EPOCH_MASK;
        if (next_epoch == 0) {
            for (int i = 0; i < SOCK_FD_CACHE_CAP; i++) {
                uint64_t m = __atomic_load_n(&sock_fd_table[i], __ATOMIC_RELAXED);
                while (sock_meta_nosig(m) != SOCK_NOSIG_UNKNOWN) {
                    uint64_t cleared = m & ~(SOCK_NOSIG_MASK << SOCK_NOSIG_SHIFT) &
                                           ~(SOCK_EPOCH_MASK << SOCK_EPOCH_SHIFT);
                    if (__atomic_compare_exchange_n(&sock_fd_table[i], &m, cleared, 1,
                                                    __ATOMIC_RELEASE, __ATOMIC_RELAXED))
                        break;
                }
            }
            next_epoch = 1;
        }
        __atomic_store_n(&nosigpipe_epoch, next_epoch, __ATOMIC_RELEASE);
        sock_fd_cas_merge(fd, old_meta, -1, -1, -1, on ? SOCK_NOSIG_ON : SOCK_NOSIG_OFF, next_epoch);
    }
    __atomic_store_n(&nosigpipe_lock, 0, __ATOMIC_RELEASE);
    sys3(SYS_futex, &nosigpipe_lock, FUTEX_WAKE_PRIVATE, 1);
    lsk_kexit();
    return r < 0 ? r : 0;
}

static int try_cached_send_flags(int fd, int linux_flags) {
    if ((linux_flags & 0x4000) || !__atomic_load_n(&nosigpipe_used, __ATOMIC_ACQUIRE))
        return linux_flags;
    if (fd >= 0 && fd < SOCK_FD_CACHE_CAP) {
        uint64_t m = __atomic_load_n(&sock_fd_table[fd], __ATOMIC_ACQUIRE);
        if (sock_meta_state(m) == SOCK_STATE_SOCK) {
            unsigned ns = sock_meta_nosig(m);
            if (ns != SOCK_NOSIG_UNKNOWN &&
                sock_meta_epoch(m) == __atomic_load_n(&nosigpipe_epoch, __ATOMIC_ACQUIRE))
                return ns == SOCK_NOSIG_ON ? (linux_flags | 0x4000) : linux_flags;
        }
    }
    return -1;
}

static long send_flags_and_cache(int cache_fd, uint64_t old_meta, int io_fd, int flags) {
    if ((flags & 0x4000) || !__atomic_load_n(&nosigpipe_used, __ATOMIC_ACQUIRE)) return flags;
    uint64_t epoch = __atomic_load_n(&nosigpipe_epoch, __ATOMIC_ACQUIRE);
    uint64_t cookie;
    long r = lsk_socket_cookie(io_fd, &cookie);
    if (r < 0) return r;
    int on = nosigpipe_lookup(cookie);
    sock_fd_cas_merge(cache_fd, old_meta, -1, -1, -1, on ? SOCK_NOSIG_ON : SOCK_NOSIG_OFF, epoch);
    return on ? flags | 0x4000 /* MSG_NOSIGNAL */ : flags;
}

#ifndef __APPLE__
#pragma weak lsk_getenv
#endif
const char *lsk_getenv(const char *name);
static int webkit_role_cache;
/* WebContent helpers (IOSWINE_WEBKIT_ROLE=content) get AF_UNIX only.
 * 0 = unknown, 1 = other role, 2 = content. */
static int webkit_content_role(void) {
    int role = __atomic_load_n(&webkit_role_cache, __ATOMIC_RELAXED);
    if (__builtin_expect(role, 1)) return role == 2;
#ifndef __APPLE__
    const char *s = lsk_getenv ? lsk_getenv("IOSWINE_WEBKIT_ROLE") : NULL;
#else
    const char *s = lsk_getenv("IOSWINE_WEBKIT_ROLE");
#endif
    static const char content[] = "content";
    role = 2;
    for (unsigned i = 0; i < sizeof content; i++)
        if (!s || s[i] != content[i]) { role = 1; break; }
    __atomic_store_n(&webkit_role_cache, role, __ATOMIC_RELAXED);
    return role == 2;
}

int lsk_socket(int domain, int type, int protocol) __asm__("_socket");
int lsk_socket(int domain, int type, int protocol) {
    int ldomain = darwin_to_linux_af(domain);
    if (ldomain != 1 /* AF_UNIX */ && webkit_content_role() &&
        (ldomain == 2 || ldomain == 10 || ldomain == 16 || ldomain == 17)) {
        set_errno(13 /* EACCES */);
        return -1;
    }
    long ret = sys3(SYS_socket, ldomain, type, protocol);
    if (ret < 0) {
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    sock_fd_set_socket((int)ret, ldomain, type, protocol);
    if (nt_on()) nt_socket((int)ret, ldomain, type, protocol);
    return (int)ret;
}

int lsk_socketpair(int domain, int type, int protocol, int sv[2]) __asm__("_socketpair");
int lsk_socketpair(int domain, int type, int protocol, int sv[2]) {
    int ldomain = darwin_to_linux_af(domain);
    long ret = sys4(SYS_socketpair, ldomain, type, protocol, (long)sv);
    if (ret < 0) {
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    sock_fd_set_socket(sv[0], ldomain, type, protocol);
    sock_fd_set_socket(sv[1], ldomain, type, protocol);
    return 0;
}
int lsk_socketpair_m(int domain, int type, int protocol, int sv[2]) __asm__("___socketpair");
int lsk_socketpair_m(int domain, int type, int protocol, int sv[2]) {
    return lsk_socketpair(domain, type, protocol, sv);
}

int lsk_bind(int fd, const void *addr, unsigned int len) __asm__("_bind");
int lsk_bind(int fd, const void *addr, unsigned int len) {
    uint8_t laddr[128];
    long llen = lsk_copy_sockaddr(laddr, addr, len);
    if (llen < 0) return socket_arg_error(fd, llen);
    return (int)socket_result(sys3(SYS_bind, fd, laddr, llen));
}
int lsk_bind_m(int fd, const void *addr, unsigned int len) __asm__("___bind");
int lsk_bind_m(int fd, const void *addr, unsigned int len) {
    return lsk_bind(fd, addr, len);
}

/* lsk_swap patches the first trie alias at each cache address. In 23G90
 * these are ___connect and ___connect_nocancel for the public connect pair. */
int lsk_connect_m(int fd, const void *addr, unsigned int len) __asm__("___connect");
int lsk_connect_m(int fd, const void *addr, unsigned int len) {
    return lsk_connect(fd, addr, len);
}
int lsk_connect_nocancel(int fd, const void *addr, unsigned int len) __asm__("_connect$NOCANCEL");
int lsk_connect_nocancel(int fd, const void *addr, unsigned int len) {
    return lsk_connect_m(fd, addr, len);
}
int lsk_connect_nocancel_m(int fd, const void *addr, unsigned int len) __asm__("___connect_nocancel");
int lsk_connect_nocancel_m(int fd, const void *addr, unsigned int len) {
    return lsk_connect_m(fd, addr, len);
}

int lsk_listen(int fd, int backlog) __asm__("_listen");
int lsk_listen(int fd, int backlog) {
    long ret = sys2(SYS_listen, fd, backlog);
    if (ret < 0) {
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    return 0;
}
int lsk_listen_m(int fd, int backlog) __asm__("___listen");
int lsk_listen_m(int fd, int backlog) {
    return lsk_listen(fd, backlog);
}

int lsk_accept(int fd, void *addr, unsigned int *len) __asm__("_accept");
int lsk_accept(int fd, void *addr, unsigned int *len) {
    uint8_t laddr[128];
    unsigned int capacity = 0, llen = sizeof(laddr);
    if (addr) {
        long r = lsk_copy_bytes(&capacity, len, sizeof(capacity));
        if (r < 0) return socket_arg_error(fd, r);
    }
    long ret = sys3(SYS_accept, fd, addr ? (long)laddr : 0, addr ? (long)&llen : 0);
    if (ret < 0) {
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    if (addr) {
        long r = copy_socket_name(addr, len, capacity, laddr, llen);
        if (r < 0) {
            sys1(SYS_close, ret);
            return (int)socket_result(r);
        }
    }
    sock_fd_copy_from_listener(fd, (int)ret);
    if (nt_on()) nt_accept(fd, (int)ret);
    return (int)ret;
}
int lsk_accept_m(int fd, void *addr, unsigned int *len) __asm__("___accept");
int lsk_accept_m(int fd, void *addr, unsigned int *len) {
    return lsk_accept(fd, addr, len);
}
int lsk_accept_nocancel(int fd, void *addr, unsigned int *len) __asm__("_accept$NOCANCEL");
int lsk_accept_nocancel(int fd, void *addr, unsigned int *len) {
    return lsk_accept(fd, addr, len);
}
int lsk_accept_nocancel_m(int fd, void *addr, unsigned int *len) __asm__("___accept_nocancel");
int lsk_accept_nocancel_m(int fd, void *addr, unsigned int *len) {
    return lsk_accept(fd, addr, len);
}

ssize_t lsk_sendto(int fd, const void *buf, size_t len, int flags, const void *to, unsigned int tolen) __asm__("_sendto");
ssize_t lsk_sendto(int fd, const void *buf, size_t len, int flags, const void *to, unsigned int tolen) {
    sock_cto_settle(fd);
    int lflags = 0;
    int ferr = darwin_to_linux_msg_flags(flags, &lflags);
    if (ferr < 0) return socket_arg_error(fd, ferr);
    uint8_t laddr[128];
    long llen = to ? lsk_copy_sockaddr(laddr, to, tolen) : 0;
    if (llen < 0) return socket_arg_error(fd, llen);
    int fast_flags = try_cached_send_flags(fd, lflags);
    if (fast_flags >= 0) {
        long ret = sys6(SYS_sendto, fd, (long)buf, len, fast_flags, to ? (long)laddr : 0, llen);
        if (nt_on()) nt_io(fd, 1, ret, to ? laddr : 0, (unsigned)llen);
        if (ret == -9 || ret == -88) lsk_sock_fd_invalidate(fd);
        return socket_result(ret);
    }
    uint64_t old_meta = sock_fd_load(fd);
    int pin = pin_socket(fd);
    long ret = pin < 0 ? pin : send_flags_and_cache(fd, old_meta, pin, lflags);
    if (ret >= 0) ret = sys6(SYS_sendto, pin, (long)buf, len, ret, to ? (long)laddr : 0, llen);
    if (pin >= 0) sys1(SYS_close, pin);
    if (nt_on()) nt_io(fd, 1, ret, to ? laddr : 0, (unsigned)llen);
    return socket_result(ret);
}
ssize_t lsk_sendto_m(int fd, const void *buf, size_t len, int flags, const void *to, unsigned int tolen) __asm__("___sendto");
ssize_t lsk_sendto_m(int fd, const void *buf, size_t len, int flags, const void *to, unsigned int tolen) {
    return lsk_sendto(fd, buf, len, flags, to, tolen);
}
ssize_t lsk_sendto_nocancel(int fd, const void *buf, size_t len, int flags, const void *to, unsigned int tolen) __asm__("_sendto$NOCANCEL");
ssize_t lsk_sendto_nocancel(int fd, const void *buf, size_t len, int flags, const void *to, unsigned int tolen) {
    return lsk_sendto(fd, buf, len, flags, to, tolen);
}
ssize_t lsk_sendto_nocancel_m(int fd, const void *buf, size_t len, int flags, const void *to, unsigned int tolen) __asm__("___sendto_nocancel");
ssize_t lsk_sendto_nocancel_m(int fd, const void *buf, size_t len, int flags, const void *to, unsigned int tolen) {
    return lsk_sendto(fd, buf, len, flags, to, tolen);
}

ssize_t lsk_recvfrom(int fd, void *buf, size_t len, int flags, void *from, unsigned int *fromlen) __asm__("_recvfrom");
ssize_t lsk_recvfrom(int fd, void *buf, size_t len, int flags, void *from, unsigned int *fromlen) {
    int lflags = 0;
    int ferr = darwin_to_linux_msg_flags(flags, &lflags);
    if (ferr < 0) return socket_arg_error(fd, ferr);
    uint8_t laddr[128];
    unsigned int capacity = 0, llen = sizeof(laddr);
    if (from) {
        long r = lsk_copy_bytes(&capacity, fromlen, sizeof(capacity));
        if (r < 0) return socket_arg_error(fd, r);
    }
    long ret = sys6(SYS_recvfrom, fd, (long)buf, len, lflags, from ? (long)laddr : 0, from ? (long)&llen : 0);
    if (len && !(lflags & 2 /* MSG_PEEK */)) ret = lsk_kevent_owed_recv_error(fd, ret);
    if (nt_on() && len && !(lflags & 2)) nt_io(fd, 0, ret, 0, 0);
    if (ret < 0) {
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    if (from) {
        long r = copy_socket_name(from, fromlen, capacity, laddr, llen);
        if (r < 0) return socket_result(r);
    }
    return ret;
}
ssize_t lsk_recvfrom_m(int fd, void *buf, size_t len, int flags, void *from, unsigned int *fromlen) __asm__("___recvfrom");
ssize_t lsk_recvfrom_m(int fd, void *buf, size_t len, int flags, void *from, unsigned int *fromlen) {
    return lsk_recvfrom(fd, buf, len, flags, from, fromlen);
}
ssize_t lsk_recvfrom_nocancel(int fd, void *buf, size_t len, int flags, void *from, unsigned int *fromlen) __asm__("_recvfrom$NOCANCEL");
ssize_t lsk_recvfrom_nocancel(int fd, void *buf, size_t len, int flags, void *from, unsigned int *fromlen) {
    return lsk_recvfrom(fd, buf, len, flags, from, fromlen);
}
ssize_t lsk_recvfrom_nocancel_m(int fd, void *buf, size_t len, int flags, void *from, unsigned int *fromlen) __asm__("___recvfrom_nocancel");
ssize_t lsk_recvfrom_nocancel_m(int fd, void *buf, size_t len, int flags, void *from, unsigned int *fromlen) {
    return lsk_recvfrom(fd, buf, len, flags, from, fromlen);
}

/* LP64 Darwin and Linux agree on iovec but not on msghdr or ancillary data. */
struct darwin_msghdr {
    void *name; uint32_t namelen;
    void *iov; int iovlen;
    void *control; uint32_t controllen; int flags;
};
struct darwin_msghdr_x {
    struct darwin_msghdr msg;
    size_t datalen;
};
struct linux_msghdr {
    void *name; uint32_t namelen;
    void *iov; size_t iovlen;
    void *control; size_t controllen; int flags;
};
_Static_assert(sizeof(struct darwin_msghdr) == 48 && offsetof(struct darwin_msghdr, flags) == 44,
               "Darwin LP64 msghdr");
_Static_assert(sizeof(struct darwin_msghdr_x) == 56 && offsetof(struct darwin_msghdr_x, datalen) == 48,
               "Darwin LP64 msghdr_x");
_Static_assert(sizeof(struct linux_msghdr) == 56 && offsetof(struct linux_msghdr, flags) == 48,
               "Linux LP64 msghdr");

static long socket_write(int fd, const void *buf, size_t count, int vectored);
long lsk_socket_write(int fd, const void *buf, size_t count, int vectored) {
    long r = socket_write(fd, buf, count, vectored);
    if (nt_on() && (count || !vectored)) nt_io(fd, 1, r, 0, 0);
    return r;
}

static long socket_write(int fd, const void *buf, size_t count, int vectored) {
    sock_cto_settle(fd);
    /* Never dup a regular file merely to inspect it: closing that alias can
     * release the process's POSIX record locks. Preserve writev count errors. */
    if (!__atomic_load_n(&nosigpipe_used, __ATOMIC_ACQUIRE) ||
        (vectored && (!count || count > 1024)))
        return sys3(vectored ? SYS_writev : SYS_write, fd, buf, count);

    if (fd >= 0 && fd < SOCK_FD_CACHE_CAP) {
        uint64_t m = __atomic_load_n(&sock_fd_table[fd], __ATOMIC_ACQUIRE);
        unsigned st = sock_meta_state(m);
        if (st == SOCK_STATE_NONSOCK)
            return sys3(vectored ? SYS_writev : SYS_write, fd, buf, count);
        if (st == SOCK_STATE_SOCK) {
            unsigned ns = sock_meta_nosig(m);
            if (ns != SOCK_NOSIG_UNKNOWN &&
                sock_meta_epoch(m) == __atomic_load_n(&nosigpipe_epoch, __ATOMIC_ACQUIRE)) {
                if (ns == SOCK_NOSIG_OFF)
                    return sys3(vectored ? SYS_writev : SYS_write, fd, buf, count);
                long r;
                if (vectored) {
                    struct linux_msghdr h = { .iov = (void *)buf, .iovlen = count };
                    r = sys3(SYS_sendmsg, fd, &h, 0x4000 /* MSG_NOSIGNAL */);
                } else {
                    r = sys6(SYS_sendto, fd, (long)buf, count, 0x4000 /* MSG_NOSIGNAL */, 0, 0);
                }
                if (r == -88 /* concurrent fd replacement with a non-socket */) {
                    lsk_sock_fd_invalidate(fd);
                    return sys3(vectored ? SYS_writev : SYS_write, fd, buf, count);
                }
                if (r == -9) lsk_sock_fd_invalidate(fd);
                return r;
            }
        }
    }

    uint64_t old_meta = sock_fd_load(fd);
    uint64_t cookie;
    long ck = lsk_socket_cookie(fd, &cookie);
    if (ck < 0) {
        if (ck == -88 /* ENOTSOCK */) sock_fd_cas_nonsock(fd, old_meta);
        return sys3(vectored ? SYS_writev : SYS_write, fd, buf, count);
    }
    int pin = (int)sys3(SYS_fcntl, fd, 1030 /* F_DUPFD_CLOEXEC */, 0);
    if (pin < 0) return pin;
    long flags = send_flags_and_cache(fd, old_meta, pin, 0);
    long r;
    if (flags == 0 || flags == -88 /* concurrent fd replacement with a non-socket */)
        r = sys3(vectored ? SYS_writev : SYS_write, pin, buf, count);
    else if (flags < 0) r = flags;
    else if (vectored) {
        struct linux_msghdr h = { .iov = (void *)buf, .iovlen = count };
        r = sys3(SYS_sendmsg, pin, &h, flags);
    } else r = sys6(SYS_sendto, pin, (long)buf, count, flags, 0, 0);
    sys1(SYS_close, pin);
    return r;
}

struct darwin_cmsg { uint32_t len; int level, type; };
struct linux_cmsg { size_t len; int level, type; };
enum { MAX_RIGHTS = 253 }; /* Linux SCM_MAX_FD */
struct linux_rights { struct linux_cmsg c; int fd[MAX_RIGHTS]; };
struct darwin_rights { struct darwin_cmsg c; int fd[MAX_RIGHTS]; };
struct ancillary_buffer { uint8_t bytes[sizeof(struct linux_rights) + 192]; };
_Static_assert(sizeof(struct darwin_cmsg) == 12 && sizeof(struct linux_cmsg) == 16, "LP64 cmsg headers");

/* Linux and Darwin use the same LP64 pktinfo payloads. IPv4 TOS is a
 * byte on receive (Linux accepts either a byte or an int on send); IPv4
 * TTL is delivered as an int by Linux and a byte by Darwin. */
struct ancillary_option {
    int linux_level, linux_type, darwin_level, darwin_type;
    unsigned linux_bytes, darwin_bytes;
    int writable;
};
static const struct ancillary_option ancillary_options[] = {
    {0, 1, 0, 27, 1, 1, 1},      /* IP_TOS -> IP_RECVTOS */
    {0, 2, 0, 24, 4, 1, 0},      /* IP_TTL -> IP_RECVTTL */
    {0, 8, 0, 26, 12, 12, 1},    /* IP_PKTINFO */
    {41, 67, 41, 36, 4, 4, 1},   /* IPV6_TCLASS */
    {41, 52, 41, 47, 4, 4, 0},   /* IPV6_HOPLIMIT */
    {41, 50, 41, 46, 20, 20, 1}, /* IPV6_PKTINFO */
    {1, 29, 0xffff, 2, 16, 16, 0}, /* SCM_TIMESTAMP: Darwin usec/pad = Linux int64 usec (< 1000000) */
};

/* Stage only recognized Darwin messages. Passing a Darwin cmsghdr straight
 * to Linux changes both its length and its level. Linux combines SCM_RIGHTS
 * records into one fd array. Each Darwin record starts on a 4-byte boundary. */
static long send_control(int cache_fd, int io_fd, const struct darwin_msghdr *d, struct ancillary_buffer *out) {
    struct linux_rights rights;
    size_t used = 0;
    unsigned count = 0;
    const uint8_t *p = d->control;
    size_t left = d->controllen;
    uint8_t small_ctrl[64];
    int staged = 0;
    if (left >= sizeof(struct darwin_cmsg) && left <= sizeof(small_ctrl)) {
        long r = lsk_copy_bytes(small_ctrl, p, left);
        if (r < 0) return r;
        p = small_ctrl;
        staged = 1;
    }
    while (left) {
        struct darwin_cmsg c;
        if (left < sizeof(c)) return -22;
        if (staged) {
            __builtin_memcpy(&c, p, sizeof(c));
        } else {
            long r = lsk_copy_bytes(&c, p, sizeof(c));
            if (r < 0) return r;
        }
        if (c.len < sizeof(c) || c.len > left) return -22;
        size_t bytes = c.len - sizeof(c);
        if (c.level == 0xffff && c.type == 1 /* SCM_RIGHTS */) {
            if (bytes % sizeof(int) || bytes > (MAX_RIGHTS - count) * sizeof(int)) return -22;
            long r = socket_cached_int(cache_fd, io_fd, 39 /* SO_DOMAIN */);
            if (r != 1 /* AF_UNIX */) return r < 0 ? r : -95;
            if (staged) {
                __builtin_memcpy(rights.fd + count, p + sizeof(c), bytes);
            } else {
                r = lsk_copy_bytes(rights.fd + count, p + sizeof(c), bytes);
                if (r < 0) return r;
            }
            count += bytes / sizeof(int);
        } else if (c.level == 0xffff && c.type == 0x1116 /* SO_NET_SERVICE_TYPE */) {
            /* Per-packet service class hint on an Internet transport. */
            int service;
            if (bytes != sizeof(service)) return -22;
            if (staged) {
                __builtin_memcpy(&service, p + sizeof(c), bytes);
            } else {
                long r = lsk_copy_bytes(&service, p + sizeof(c), bytes);
                if (r < 0) return r;
            }
            long r = socket_cached_int(cache_fd, io_fd, 39 /* SO_DOMAIN */);
            if (r != 2 && r != 10) return r < 0 ? r : -95;
            r = socket_cached_int(cache_fd, io_fd, 3 /* SO_TYPE */);
            if (r != 1 && r != 2) return r < 0 ? r : -95;
        } else if (c.level == 0 || c.level == 41) {
            int tos = !c.level && (c.type == 3 || c.type == 27);
            const struct ancillary_option *opt = NULL;
            for (unsigned i = 0; i < sizeof(ancillary_options) / sizeof(*ancillary_options); i++) {
                const struct ancillary_option *o = ancillary_options + i;
                if (o->writable && o->darwin_level == c.level && o->darwin_type == (tos ? 27 : c.type)) {
                    opt = o;
                    break;
                }
            }
            if (!opt) return -95;
            if (opt->darwin_bytes != bytes && !(tos && bytes == 4)) return -22;
            if (socket_cached_int(cache_fd, io_fd, 39) != (c.level ? 10 : 2)) return -95;
            struct linux_cmsg header = {sizeof(header) + bytes, opt->linux_level, opt->linux_type};
            size_t space = (header.len + 7) & ~(size_t)7;
            if (space > sizeof(out->bytes) - used) return -90;
            __builtin_memset(out->bytes + used, 0, space);
            __builtin_memcpy(out->bytes + used, &header, sizeof(header));
            if (staged) __builtin_memcpy(out->bytes + used + sizeof(header), p + sizeof(c), bytes);
            else {
                long r = lsk_copy_bytes(out->bytes + used + sizeof(header), p + sizeof(c), bytes);
                if (r < 0) return r;
            }
            used += space;
        } else return -95; /* EOPNOTSUPP: never silently send without a requested control */
        size_t step = (c.len + (size_t)3) & ~(size_t)3;
        if (step >= left) break;
        p += step;
        left -= step;
    }
    if (count) {
        rights.c = (struct linux_cmsg){sizeof(rights.c) + count * sizeof(int), 1, 1};
        if (rights.c.len > sizeof(out->bytes) - used) return -90;
        __builtin_memcpy(out->bytes + used, &rights, rights.c.len);
        used += rights.c.len;
    }
    return used;
}

/* Gather the descriptors installed by the kernel, even when MSG_CTRUNC is
 * set or copyout subsequently fails. Unsupported records are reported lost. */
static unsigned receive_rights(const struct linux_msghdr *h, struct darwin_rights *rights,
                               uint8_t *metadata, unsigned capacity, unsigned *used, int *flags) {
    const uint8_t *p = h->control;
    size_t left = h->controllen;
    unsigned count = 0;
    while (left >= sizeof(struct linux_cmsg)) {
        struct linux_cmsg c;
        __builtin_memcpy(&c, p, sizeof(c));
        if (c.len < sizeof(c) || c.len > left) break;
        if (c.level == 1 && c.type == 1) {
            size_t bytes = c.len - sizeof(c);
            /* Linux limits the complete skb's rights list to SCM_MAX_FD. */
            __builtin_memcpy(rights->fd + count, p + sizeof(c), bytes);
            count += bytes / sizeof(int);
        } else {
            const uint8_t *data = p + sizeof(c);
            int delivered = 0;
            for (unsigned i = 0; i < sizeof(ancillary_options) / sizeof(*ancillary_options); i++) {
                const struct ancillary_option *o = ancillary_options + i;
                if (o->linux_level != c.level || o->linux_type != c.type || o->linux_bytes != c.len - sizeof(c))
                    continue;
                struct darwin_cmsg header = {sizeof(header) + o->darwin_bytes, o->darwin_level, o->darwin_type};
                if (header.len > capacity - *used) break;
                __builtin_memcpy(metadata + *used, &header, sizeof(header));
                __builtin_memcpy(metadata + *used + sizeof(header), data, o->darwin_bytes);
                unsigned step = (header.len + 3u) & ~3u;
                if (step > capacity - *used) step = capacity - *used;
                *used += step;
                delivered = 1;
                break;
            }
            if (!delivered) *flags |= D_MSG_CTRUNC;
        }
        size_t step = (c.len + 7) & ~(size_t)7;
        if (step >= left) break;
        p += step;
        left -= step;
    }
    return count;
}

static long message_io(int cache_fd, int io_fd, void *msg, int flags, int resolved_linux_flags,
                       int nonblock, int receive, int extended) {
    struct darwin_msghdr_x result;
    struct darwin_msghdr *d = &result.msg;
    long r = lsk_copy_bytes(d, msg, sizeof(*d));
    if (r < 0) return r;
    if (d->iovlen <= 0 || d->iovlen > 1024) return -90; /* XNU EMSGSIZE */
    int linux_flags = resolved_linux_flags;
    if (linux_flags < 0) {
        linux_flags = 0;
        int ferr = darwin_to_linux_msg_flags(flags, &linux_flags);
        if (ferr < 0) return ferr;
    }
    if (nonblock) linux_flags |= 0x40; /* internal batch polling, not an output flag */

    struct linux_msghdr h = { .iov = d->iov, .iovlen = (size_t)d->iovlen };
    uint8_t addr[128];
    if (d->name) {
        h.name = addr;
        h.namelen = sizeof(addr);
        if (!receive) {
            r = lsk_copy_sockaddr(addr, d->name, d->namelen);
            if (r < 0) return r;
            h.namelen = (unsigned)r;
        }
    }
    struct ancillary_buffer control;
    if (d->controllen) {
        if (!d->control) return -14;
        if (receive) {
            h.controllen = sizeof(control);
        } else {
            r = send_control(cache_fd, io_fd, d, &control);
            if (r < 0) return r;
            h.controllen = (size_t)r;
        }
        if (h.controllen) h.control = &control;
    }

    r = sys3(receive ? SYS_recvmsg : SYS_sendmsg, io_fd, &h, linux_flags);
    if (receive && !(linux_flags & 2 /* MSG_PEEK */)) r = lsk_kevent_owed_recv_error(cache_fd, r);
    /* Batch polling (nonblock) items after the first: EAGAIN ends the batch normally. */
    if (nt_on() && !(linux_flags & 2) && !(nonblock && r == -11))
        nt_io(cache_fd, !receive, r, !receive && d->name ? addr : 0, !receive && d->name ? (unsigned)h.namelen : 0);
    if (r < 0) return r;
    result.datalen = (size_t)r;
    long err = 0;
    if (!receive) {
        if (extended) err = lsk_copy_bytes((uint8_t *)msg + sizeof(*d), &result.datalen, sizeof(result.datalen));
        return err < 0 ? err : r;
    }
    d->flags = (flags & ~D_MSG_TRUNC) | (h.flags & 1);
    if (h.flags & 0x80) d->flags |= D_MSG_EOR;
    if (h.flags & 0x20) d->flags |= D_MSG_TRUNC;
    if (h.flags & 8)    d->flags |= D_MSG_CTRUNC;

    struct darwin_rights rights;
    uint8_t metadata[192] = {0};
    unsigned used = 0;
    unsigned installed = receive_rights(&h, &rights, metadata,
        d->controllen < sizeof(metadata) ? d->controllen : sizeof(metadata), &used, &d->flags);
    unsigned left = d->controllen - used;
    unsigned capacity = left > sizeof(rights.c) ? (left - sizeof(rights.c)) / sizeof(int) : 0;
    unsigned deliver = installed < capacity ? installed : capacity;
    d->controllen = used;
    if (installed > deliver) d->flags |= D_MSG_CTRUNC;
    if (d->name && h.namelen >= 2) {
        unsigned count = d->namelen < h.namelen ? d->namelen : h.namelen;
        if (count > sizeof(addr)) count = sizeof(addr);
        linux_to_darwin_sockaddr(addr, h.namelen, addr);
        err = lsk_copy_bytes(d->name, addr, count);
    }
    d->namelen = h.namelen;
    if (!err && used) err = lsk_copy_bytes(d->control, metadata, used);
    if (!err && deliver) {
        rights.c = (struct darwin_cmsg){ sizeof(rights.c) + deliver * sizeof(int), 0xffff, 1 };
        err = lsk_copy_bytes((uint8_t *)d->control + used, &rights, rights.c.len);
        d->controllen += rights.c.len;
    }
    if (!err) err = lsk_copy_bytes(msg, &result, extended ? sizeof(result) : sizeof(*d));
    if (!err) {
        for (unsigned i = 0; i < deliver; i++) lsk_sock_fd_invalidate(rights.fd[i]);
    }
    for (unsigned i = err ? 0 : deliver; i < installed; i++) sys1(SYS_close, rights.fd[i]);
    return err < 0 ? err : r;
}

/* Validate the descriptor before inspecting user memory, and use that same
 * open socket for the protocol check, send flags and actual operation. */
static long darwin_messages(int fd, void *msg, unsigned count, int flags, int receive, int extended) {
    if (!receive) sock_cto_settle(fd);
    if (!count) return 0;
    int linux_flags = 0;
    int trunc = receive && (flags & D_MSG_TRUNC);
    int ferr = darwin_to_linux_msg_flags(trunc ? flags & ~D_MSG_TRUNC : flags, &linux_flags);
    if (ferr < 0) return socket_arg_errno(fd, ferr);

    /* Fast path for single recvmsg/sendmsg (and single-item *_x): avoid
     * pin_socket/close when SO_NOSIGPIPE is already resolved in cache. */
    if (!trunc && (!extended || count == 1)) {
        int fast_flags = receive ? linux_flags : try_cached_send_flags(fd, linux_flags);
        if (fast_flags >= 0) {
            long r = message_io(fd, fd, msg, flags, fast_flags, 0, receive, extended);
            if (r == -14 || r == -22 || r == -90 || r == -95) return socket_arg_errno(fd, r);
            if (r == -9 || r == -88) lsk_sock_fd_invalidate(fd);
            if (!extended || r < 0) return r;
            if (receive && !r && socket_cached_int(fd, fd, 3 /* SO_TYPE */) == 1 /* SOCK_STREAM */) return 0;
            return 1;
        }
    }

    uint64_t old_meta = sock_fd_load(fd);
    int pin = pin_socket(fd);
    if (pin < 0) return pin;
    if (trunc) {
        if (socket_int(pin, 3) != 2 /* SOCK_DGRAM */) { sys1(SYS_close, pin); return -95; }
        linux_flags |= 0x20; /* MSG_TRUNC is destructive on a stream; use only this pinned datagram. */
    }
    long resolved = receive ? linux_flags : send_flags_and_cache(fd, old_meta, pin, linux_flags);
    long r = resolved < 0 ? resolved : (msg ? 0 : -14);
    for (unsigned i = 0; r >= 0 && i < count; i++) {
        void *item = (uint8_t *)msg + (size_t)i * sizeof(struct darwin_msghdr_x);
        r = message_io(fd, pin, item, flags, (int)resolved, i != 0, receive, extended);
        if (!extended) break;
        if (r < 0 || (receive && !r && socket_cached_int(fd, pin, 3 /* SO_TYPE */) == 1 /* SOCK_STREAM */)) {
            if (i) r = i;
            break;
        }
        r = (long)i + 1;
    }
    sys1(SYS_close, pin);
    return r;
}

ssize_t lsk_sendmsg(int fd, const void *msg, int flags) __asm__("_sendmsg");
ssize_t lsk_sendmsg(int fd, const void *msg, int flags) {
    long ret = darwin_messages(fd, (void *)msg, 1, flags, 0, 0);
    if (ret < 0) {
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    return ret;
}
ssize_t lsk_sendmsg_m(int fd, const void *msg, int flags) __asm__("___sendmsg");
ssize_t lsk_sendmsg_m(int fd, const void *msg, int flags) {
    return lsk_sendmsg(fd, msg, flags);
}
ssize_t lsk_sendmsg_nocancel(int fd, const void *msg, int flags) __asm__("_sendmsg$NOCANCEL");
ssize_t lsk_sendmsg_nocancel(int fd, const void *msg, int flags) {
    return lsk_sendmsg(fd, msg, flags);
}
ssize_t lsk_sendmsg_nocancel_m(int fd, const void *msg, int flags) __asm__("___sendmsg_nocancel");
ssize_t lsk_sendmsg_nocancel_m(int fd, const void *msg, int flags) {
    return lsk_sendmsg(fd, msg, flags);
}

ssize_t lsk_recvmsg(int fd, void *msg, int flags) __asm__("_recvmsg");
ssize_t lsk_recvmsg(int fd, void *msg, int flags) {
    long ret = darwin_messages(fd, msg, 1, flags, 1, 0);
    if (ret < 0) {
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    return ret;
}
ssize_t lsk_recvmsg_m(int fd, void *msg, int flags) __asm__("___recvmsg");
ssize_t lsk_recvmsg_m(int fd, void *msg, int flags) {
    return lsk_recvmsg(fd, msg, flags);
}
ssize_t lsk_recvmsg_nocancel(int fd, void *msg, int flags) __asm__("_recvmsg$NOCANCEL");
ssize_t lsk_recvmsg_nocancel(int fd, void *msg, int flags) {
    return lsk_recvmsg(fd, msg, flags);
}
ssize_t lsk_recvmsg_nocancel_m(int fd, void *msg, int flags) __asm__("___recvmsg_nocancel");
ssize_t lsk_recvmsg_nocancel_m(int fd, void *msg, int flags) {
    return lsk_recvmsg(fd, msg, flags);
}

ssize_t lsk_sendmsg_x(int fd, struct darwin_msghdr_x *msgp, unsigned int cnt, int flags) __asm__("_sendmsg_x");
ssize_t lsk_sendmsg_x(int fd, struct darwin_msghdr_x *msgp, unsigned int cnt, int flags) {
    long r = darwin_messages(fd, msgp, cnt, flags, 0, 1);
    if (r >= 0) return r;
    set_errno(linux_to_darwin_errno(r));
    return -1;
}

ssize_t lsk_recvmsg_x(int fd, struct darwin_msghdr_x *msgp, unsigned int cnt, int flags) __asm__("_recvmsg_x");
ssize_t lsk_recvmsg_x(int fd, struct darwin_msghdr_x *msgp, unsigned int cnt, int flags) {
    long r = darwin_messages(fd, msgp, cnt, flags, 1, 1);
    if (r >= 0) return r;
    set_errno(linux_to_darwin_errno(r));
    return -1;
}

/* Darwin arm64 sys/socket.h, netinet/tcp.h, netinet/in.h and netinet6/in6.h
 * -> Linux asm-generic/socket.h, linux/tcp.h, linux/in.h and linux/in6.h.
 * Value/length rules: XNU uipc_socket.c (sooptcopy{in,out}, sogetoptlock)
 * and tcp_usrreq.c (tcp_ctloutput). Never pass unknown names through:
 * e.g. Darwin TCP_NOPUSH (4) would silently set Linux TCP_KEEPIDLE. */
enum {
    DARWIN_SOL_SOCKET = 0xffff,
    LINUX_SOL_SOCKET  = 1,
    LSK_IPPROTO_IP    = 0,
    LSK_IPPROTO_TCP   = 6,
    LSK_IPPROTO_IPV6  = 41,
};

enum sockopt_format {
    OPT_INT,
    OPT_FLAG,
    OPT_BUF_SIZE,   /* Linux doubles SO_SNDBUF/SO_RCVBUF internally; halve on getsockopt. */
    OPT_ERROR,
    OPT_TYPE,
    OPT_TIMEVAL,
    OPT_LINGER,     /* Darwin SO_LINGER uses 1/100s ticks; Linux uses seconds. */
    OPT_LINGER_SEC, /* Darwin SO_LINGER_SEC uses seconds directly. */
    OPT_NOSIGPIPE,  /* Socket-description flag -> Linux MSG_NOSIGNAL on send. */
    OPT_IOCTL_RO,   /* Read-only socket int queried via Linux ioctl (SO_NREAD/SO_NWRITE). */
    OPT_MSEC_SEC,   /* Darwin seconds <-> Linux milliseconds (TCP_CONNECTIONTIMEOUT). */
    OPT_SERVICE,    /* SO_NET_SERVICE_TYPE / SO_TRAFFIC_CLASS hint. */
    OPT_NECP_UUID,
    OPT_PMTU,       /* Darwin boolean -> Linux IP_PMTUDISC_DONT / DO. */
    OPT_BOUND_IF,
    OPT_ATTRIBUTES,
};

struct socket_option {
    int level, name, linux_level, linux_name;
    enum sockopt_format format;
    int true_value; /* XNU returns the enabled flag bits, not necessarily 1. */
};

static const struct socket_option socket_options[] = {
    { DARWIN_SOL_SOCKET, 0x0400, 1, 29, OPT_FLAG, 0x0400 }, /* SO_TIMESTAMP */
    { DARWIN_SOL_SOCKET, 0x1104, 0, 0, OPT_SERVICE, 0 }, /* SO_RECV_ANYIF */
    { DARWIN_SOL_SOCKET, 0x1109, 0, 0, OPT_ATTRIBUTES, 0 }, /* SO_NECP_ATTRIBUTES */
    { DARWIN_SOL_SOCKET, 0x1118, 0, 0, OPT_SERVICE, 0 }, /* SO_INTCOPROC_ALLOW */
    { DARWIN_SOL_SOCKET, 0x10000, 0, 0, OPT_SERVICE, 0 }, /* SO_NOWAKEFROMSLEEP */
    { LSK_IPPROTO_TCP, 4, 6, 3, OPT_FLAG, 1 }, /* TCP_NOPUSH -> TCP_CORK */
    { LSK_IPPROTO_TCP, 0x105, 6, 30, OPT_FLAG, 1 }, /* TCP_FASTOPEN_CONNECT */
    { LSK_IPPROTO_TCP, 0x103, 0, 0, OPT_SERVICE, 0 }, /* TCP_SENDMOREACKS */
    { LSK_IPPROTO_TCP, 0x104, 0, 0, OPT_SERVICE, 0 }, /* TCP_ENABLE_ECN */
    { LSK_IPPROTO_TCP, 0x208, 0, 0, OPT_SERVICE, 0 }, /* TCP_NOTIMEWAIT */
    { LSK_IPPROTO_IP, 24, 0, 12, OPT_FLAG, 1 }, /* IP_RECVTTL */
    { LSK_IPPROTO_IP, 25, 1, 62, OPT_BOUND_IF, 0 }, /* IP_BOUND_IF */
    { LSK_IPPROTO_IP, 26, 0, 8, OPT_FLAG, 1 }, /* IP_PKTINFO */
    { LSK_IPPROTO_IP, 27, 0, 13, OPT_FLAG, 1 }, /* IP_RECVTOS */
    { LSK_IPPROTO_IP, 28, 0, 10, OPT_PMTU, 0 }, /* IP_DONTFRAG */
    { LSK_IPPROTO_IPV6, 35, 41, 66, OPT_FLAG, 1 }, /* IPV6_RECVTCLASS */
    { LSK_IPPROTO_IPV6, 37, 41, 51, OPT_FLAG, 1 }, /* IPV6_RECVHOPLIMIT */
    { LSK_IPPROTO_IPV6, 61, 41, 49, OPT_FLAG, 1 }, /* IPV6_RECVPKTINFO */
    { LSK_IPPROTO_IPV6, 62, 41, 23, OPT_PMTU, 0 }, /* IPV6_DONTFRAG */
    { LSK_IPPROTO_IPV6, 125, 1, 62, OPT_BOUND_IF, 0 }, /* IPV6_BOUND_IF */
    { DARWIN_SOL_SOCKET, 0x0004, LINUX_SOL_SOCKET, 2,      OPT_FLAG,       0x0004 }, /* SO_REUSEADDR */
    { DARWIN_SOL_SOCKET, 0x0008, LINUX_SOL_SOCKET, 9,      OPT_FLAG,       0x0008 }, /* SO_KEEPALIVE */
    { DARWIN_SOL_SOCKET, 0x0010, LINUX_SOL_SOCKET, 5,      OPT_FLAG,       0x0010 }, /* SO_DONTROUTE */
    { DARWIN_SOL_SOCKET, 0x0020, LINUX_SOL_SOCKET, 6,      OPT_FLAG,       0x0020 }, /* SO_BROADCAST */
    { DARWIN_SOL_SOCKET, 0x0080, LINUX_SOL_SOCKET, 13,     OPT_LINGER,     0      }, /* SO_LINGER */
    { DARWIN_SOL_SOCKET, 0x0100, LINUX_SOL_SOCKET, 10,     OPT_FLAG,       0x0100 }, /* SO_OOBINLINE */
    { DARWIN_SOL_SOCKET, 0x0200, LINUX_SOL_SOCKET, 15,     OPT_FLAG,       0x0200 }, /* SO_REUSEPORT */
    { DARWIN_SOL_SOCKET, 0x1001, LINUX_SOL_SOCKET, 7,      OPT_BUF_SIZE,   0      }, /* SO_SNDBUF */
    { DARWIN_SOL_SOCKET, 0x1002, LINUX_SOL_SOCKET, 8,      OPT_BUF_SIZE,   0      }, /* SO_RCVBUF */
    { DARWIN_SOL_SOCKET, 0x1003, LINUX_SOL_SOCKET, 19,     OPT_INT,        0      }, /* SO_SNDLOWAT */
    { DARWIN_SOL_SOCKET, 0x1004, LINUX_SOL_SOCKET, 18,     OPT_INT,        0      }, /* SO_RCVLOWAT */
    { DARWIN_SOL_SOCKET, 0x1005, LINUX_SOL_SOCKET, 21,     OPT_TIMEVAL,    0      }, /* SO_SNDTIMEO */
    { DARWIN_SOL_SOCKET, 0x1006, LINUX_SOL_SOCKET, 20,     OPT_TIMEVAL,    0      }, /* SO_RCVTIMEO */
    { DARWIN_SOL_SOCKET, 0x1007, LINUX_SOL_SOCKET, 4,      OPT_ERROR,      0      }, /* SO_ERROR */
    { DARWIN_SOL_SOCKET, 0x1008, LINUX_SOL_SOCKET, 3,      OPT_TYPE,       0      }, /* SO_TYPE */
    { DARWIN_SOL_SOCKET, 0x1020, 0,                0x541b, OPT_IOCTL_RO,   0      }, /* SO_NREAD -> FIONREAD */
    { DARWIN_SOL_SOCKET, 0x1022, 0,                0,      OPT_NOSIGPIPE,  1      }, /* SO_NOSIGPIPE */
    { DARWIN_SOL_SOCKET, 0x1024, 0,                0x5411, OPT_IOCTL_RO,   0      }, /* SO_NWRITE -> TIOCOUTQ */
    { DARWIN_SOL_SOCKET, 0x1080, LINUX_SOL_SOCKET, 13,     OPT_LINGER_SEC, 0      }, /* SO_LINGER_SEC */
    { DARWIN_SOL_SOCKET, 0x1086, 0,                0,      OPT_SERVICE,    0      }, /* SO_TRAFFIC_CLASS */
    { DARWIN_SOL_SOCKET, 0x1111, 0,                0,      OPT_NECP_UUID,  0      }, /* SO_NECP_CLIENTUUID */
    { DARWIN_SOL_SOCKET, 0x1116, 0,                0,      OPT_SERVICE,    0      }, /* SO_NET_SERVICE_TYPE */
    { LSK_IPPROTO_TCP,   0x0001, LSK_IPPROTO_TCP,  1,      OPT_FLAG,       4      }, /* TCP_NODELAY: TF_NODELAY */
    { LSK_IPPROTO_TCP,   0x0002, LSK_IPPROTO_TCP,  2,      OPT_INT,        0      }, /* TCP_MAXSEG */
    { LSK_IPPROTO_TCP,   0x0010, LSK_IPPROTO_TCP,  4,      OPT_INT,        0      }, /* TCP_KEEPALIVE -> TCP_KEEPIDLE */
    { LSK_IPPROTO_TCP,   0x0020, LSK_IPPROTO_TCP,  18,     OPT_MSEC_SEC,   0      }, /* TCP_CONNECTIONTIMEOUT -> TCP_USER_TIMEOUT */
    { LSK_IPPROTO_TCP,   0x0101, LSK_IPPROTO_TCP,  5,      OPT_INT,        0      }, /* TCP_KEEPINTVL */
    { LSK_IPPROTO_TCP,   0x0102, LSK_IPPROTO_TCP,  6,      OPT_INT,        0      }, /* TCP_KEEPCNT */
    { LSK_IPPROTO_TCP,   0x0201, LSK_IPPROTO_TCP,  25,     OPT_INT,        0      }, /* TCP_NOTSENT_LOWAT */
    { LSK_IPPROTO_IP,    3,      LSK_IPPROTO_IP,   1,      OPT_INT,        0      }, /* IP_TOS */
    { LSK_IPPROTO_IP,    4,      LSK_IPPROTO_IP,   2,      OPT_INT,        0      }, /* IP_TTL */
    { LSK_IPPROTO_IPV6,  4,      LSK_IPPROTO_IPV6, 16,     OPT_INT,        0      }, /* IPV6_UNICAST_HOPS */
    { LSK_IPPROTO_IPV6,  27,     LSK_IPPROTO_IPV6, 26,     OPT_FLAG,       1      }, /* IPV6_V6ONLY */
    { LSK_IPPROTO_IPV6,  36,     LSK_IPPROTO_IPV6, 67,     OPT_INT,        0      }, /* IPV6_TCLASS */
};

static const struct socket_option *socket_option(int level, int name) {
    for (size_t i = 0; i < sizeof(socket_options) / sizeof(socket_options[0]); i++) {
        if (socket_options[i].level == level && socket_options[i].name == name)
            return &socket_options[i];
    }
    return NULL;
}

struct darwin_socket_timeval { int64_t sec; int32_t usec; int32_t pad; };
struct linux_socket_timeval { int64_t sec, usec; };
struct socket_linger { int l_onoff; int l_linger; };

static int sockopt_result(long result) {
    if (result >= 0) return 0;
    set_errno(linux_to_darwin_errno(result));
    return -1;
}

/* XNU looks up the socket before inspecting the option. On shim-side errors
 * use a side-effect-free descriptor check; never read/clear SO_ERROR here. */
static long sockopt_check_socket(int fd) {
    int type;
    unsigned int size = sizeof(type);
    return sys5(SYS_getsockopt, fd, LINUX_SOL_SOCKET, 3 /* SO_TYPE */, &type, &size);
}

static int sockopt_invalid(int fd, long result) {
    long ret = sockopt_check_socket(fd);
    return sockopt_result(ret < 0 ? ret : result);
}

int lsk_setsockopt(int fd, int level, int optname, const void *optval, unsigned int optlen) __asm__("_setsockopt");
int lsk_setsockopt(int fd, int level, int optname, const void *optval, unsigned int optlen) {
    if (!optval && optlen) return sockopt_result(-14 /* EFAULT */);
    const struct socket_option *opt = socket_option(level, optname);
    if (!opt || opt->format == OPT_ERROR || opt->format == OPT_TYPE || opt->format == OPT_IOCTL_RO)
        return sockopt_invalid(fd, -92 /* ENOPROTOOPT */);

    if (opt->format == OPT_NECP_UUID) {
        uint8_t id[16];
        if (optlen < sizeof(id)) return sockopt_invalid(fd, -22);
        long ret = lsk_copy_bytes(id, optval, sizeof(id));
        if (ret < 0) return sockopt_invalid(fd, ret);
        return sockopt_result(lsk_necp_socket_uuid(fd, id, 1));
    }

    if (opt->format == OPT_ATTRIBUTES) {
        /* NECP consumes a variable-length TLV blob, not an int. */
        uint8_t attributes[4 * (5 + 253)]; /* four XNU TLV headers and max-sized strings */
        if (optlen > sizeof(attributes)) return sockopt_result(sockopt_check_socket(fd));
        return sockopt_invalid(fd, lsk_copy_bytes(attributes, optval, optlen));
    }
    if (opt->format == OPT_PMTU || opt->format == OPT_BOUND_IF) {
        int value;
        if (optlen < sizeof(value)) return sockopt_invalid(fd, -22);
        long r = lsk_copy_bytes(&value, optval, sizeof(value));
        if (r < 0) return sockopt_invalid(fd, r);
        if (opt->format == OPT_PMTU) {
            value = value ? 2 : 0;
            return sockopt_result(sys5(SYS_setsockopt, fd, level, opt->linux_name, &value, sizeof(value)));
        }
        int pin = pin_socket(fd);
        if (pin < 0) return sockopt_result(pin);
        long family = socket_int(pin, 39);
        r = family == (level == LSK_IPPROTO_IP ? 2 : 10) ? lsk_bind_socket_interface(pin, value) : -92;
        sys1(SYS_close, pin);
        return sockopt_result(r);
    }

    if (opt->format == OPT_TIMEVAL) {
        struct darwin_socket_timeval tv;
        if (optlen < sizeof(tv)) return sockopt_invalid(fd, -22 /* EINVAL */);
        long ret = lsk_copy_bytes(&tv, optval, sizeof(tv));
        if (ret < 0) return sockopt_invalid(fd, ret);
        if (tv.sec < 0 || tv.usec < 0 || tv.usec >= 1000000)
            return sockopt_invalid(fd, -33 /* EDOM */);
        struct linux_socket_timeval linux_tv = { tv.sec, tv.usec };
        return sockopt_result(sys5(SYS_setsockopt, fd, opt->linux_level, opt->linux_name, &linux_tv, sizeof(linux_tv)));
    }

    if (opt->format == OPT_LINGER || opt->format == OPT_LINGER_SEC) {
        struct socket_linger l;
        if (optlen < sizeof(l)) return sockopt_invalid(fd, -22 /* EINVAL */);
        long ret = lsk_copy_bytes(&l, optval, sizeof(l));
        if (ret < 0) return sockopt_invalid(fd, ret);
        if (l.l_linger < 0) return sockopt_invalid(fd, -22 /* EINVAL */);
        if (opt->format == OPT_LINGER && l.l_onoff && l.l_linger > 0) {
            l.l_linger = (l.l_linger > 0x7fffffff - 99) ? (0x7fffffff / 100) : (l.l_linger + 99) / 100;
        }
        return sockopt_result(sys5(SYS_setsockopt, fd, opt->linux_level, opt->linux_name, &l, sizeof(l)));
    }

    if (opt->format == OPT_NOSIGPIPE || opt->format == OPT_SERVICE) {
        long chk = sockopt_check_socket(fd);
        if (chk < 0) return sockopt_result(chk);
        if (level == LSK_IPPROTO_TCP && socket_int(fd, 38) != 6) return sockopt_result(-92);
        if (optlen < sizeof(int)) return sockopt_result(-22 /* EINVAL */);
        int val = 0;
        long ret = lsk_copy_bytes(&val, optval, sizeof(val));
        if (ret < 0) return sockopt_result(ret);
        if (opt->format == OPT_NOSIGPIPE) {
            return sockopt_result(nosigpipe_set(fd, val != 0));
        }
        if (val < 0) return sockopt_result(-22 /* EINVAL */);
        return 0;
    }

    if (opt->format == OPT_MSEC_SEC) {
        if (optlen < sizeof(int)) return sockopt_invalid(fd, -22 /* EINVAL */);
        int sec = 0;
        long ret = lsk_copy_bytes(&sec, optval, sizeof(sec));
        if (ret < 0) return sockopt_invalid(fd, ret);
        if (sec < 0) return sockopt_invalid(fd, -22 /* EINVAL */);
        int ms = sec > (0x7fffffff / 1000) ? 0x7fffffff : sec * 1000;
        if (fd < 0 || fd >= SOCK_FD_CACHE_CAP)
            return sockopt_result(sys5(SYS_setsockopt, fd, opt->linux_level, opt->linux_name, &ms, sizeof(ms)));
        /* Unconnected or connecting: bound the handshake. Established: the
         * setup deadline no longer applies, so leave Linux unbounded. */
        uint8_t info[8] = {0};
        unsigned ilen = sizeof(info);
        long r = sys5(SYS_getsockopt, fd, LSK_IPPROTO_TCP, 11 /* TCP_INFO */, info, &ilen);
        if (r < 0) return sockopt_result(r);
        int established = info[0] != 7 /* CLOSE */ && info[0] != 2 && info[0] != 3;
        int linux_ms = established ? 0 : ms;
        r = sys5(SYS_setsockopt, fd, opt->linux_level, opt->linux_name, &linux_ms, sizeof(linux_ms));
        if (r < 0) return sockopt_result(r);
        __atomic_store_n(&sock_cto_secs[fd], (uint32_t)sec, __ATOMIC_RELEASE);
        __atomic_store_n(&sock_cto_armed[fd], (uint8_t)(!established && ms), __ATOMIC_RELEASE);
        return 0;
    }

    /* sooptcopyin ignores input beyond the integer, even for UINT_MAX. */
    if (optlen > sizeof(int)) optlen = sizeof(int);
    return sockopt_result(sys5(SYS_setsockopt, fd, opt->linux_level, opt->linux_name, optval, optlen));
}

int lsk_getsockopt(int fd, int level, int optname, void *optval, unsigned int *optlen) __asm__("_getsockopt");
int lsk_getsockopt(int fd, int level, int optname, void *optval, unsigned int *optlen) {
    unsigned int capacity = 0;
    if (optval) {
        long ret = lsk_copy_bytes(&capacity, optlen, sizeof(capacity));
        if (ret < 0) return sockopt_invalid(fd, ret);
    }
    const struct socket_option *opt = socket_option(level, optname);
    if (!opt) return sockopt_invalid(fd, -92 /* ENOPROTOOPT */);

    union {
        int integer;
        struct linux_socket_timeval tv;
        struct socket_linger linger;
        uint8_t uuid[16];
    } linux_value;
    unsigned int size = sizeof(int);
    if (opt->format == OPT_TIMEVAL) size = sizeof(linux_value.tv);
    else if (opt->format == OPT_LINGER || opt->format == OPT_LINGER_SEC) size = sizeof(linux_value.linger);

    long ret;
    if (opt->format == OPT_NECP_UUID) {
        size = sizeof(linux_value.uuid);
        ret = lsk_necp_socket_uuid(fd, linux_value.uuid, 0);
    } else if (opt->format == OPT_NOSIGPIPE) {
        uint64_t cookie;
        ret = lsk_socket_cookie(fd, &cookie);
        if (ret >= 0) linux_value.integer = nosigpipe_lookup(cookie);
    } else if (opt->format == OPT_SERVICE || opt->format == OPT_ATTRIBUTES) {
        ret = sockopt_check_socket(fd);
        if (!ret && level == LSK_IPPROTO_TCP && socket_int(fd, 38) != 6) ret = -92;
        if (opt->format == OPT_ATTRIBUTES) size = 0;
        if (ret >= 0) linux_value.integer = 0;
    } else if (opt->format == OPT_IOCTL_RO) {
        ret = sockopt_check_socket(fd);
        if (ret >= 0) {
            linux_value.integer = 0;
            ret = sys3(SYS_ioctl, fd, opt->linux_name, &linux_value.integer);
        }
    } else {
        if (opt->format == OPT_BOUND_IF && socket_int(fd, 39) != (level == LSK_IPPROTO_IP ? 2 : 10))
            return sockopt_invalid(fd, -92);
        ret = sys5(SYS_getsockopt, fd, opt->linux_level, opt->linux_name, &linux_value, &size);
    }
    if (ret < 0) return sockopt_result(ret);

    struct darwin_socket_timeval tv;
    const void *value = &linux_value;
    if (opt->format == OPT_TIMEVAL) {
        tv = (struct darwin_socket_timeval){ linux_value.tv.sec, (int32_t)linux_value.tv.usec, 0 };
        value = &tv;
        size = sizeof(tv);
    } else if (opt->format == OPT_LINGER) {
        if (linux_value.linger.l_onoff && linux_value.linger.l_linger > 0) {
            linux_value.linger.l_linger = linux_value.linger.l_linger > (0x7fffffff / 100)
                ? 0x7fffffff : linux_value.linger.l_linger * 100;
        }
        size = sizeof(linux_value.linger);
    } else if (opt->format == OPT_BUF_SIZE) {
        linux_value.integer /= 2;
    } else if (opt->format == OPT_MSEC_SEC) {
        linux_value.integer /= 1000;
        if (fd >= 0 && fd < SOCK_FD_CACHE_CAP && __atomic_load_n(&sock_cto_secs[fd], __ATOMIC_ACQUIRE))
            linux_value.integer = (int)__atomic_load_n(&sock_cto_secs[fd], __ATOMIC_ACQUIRE);
    } else if (opt->format == OPT_ERROR) {
        /* Linux returns a positive pending errno and clears it in that read.
         * An error already consumed to fill a kevent's EV_EOF fflags is
         * still owed to the application. */
        if (!linux_value.integer) linux_value.integer = lsk_kevent_take_sock_error(fd);
        if (nt_on()) nt_soerror(fd, linux_value.integer);
        linux_value.integer = linux_to_darwin_errno(-(long)linux_value.integer);
    } else if (opt->format == OPT_PMTU) {
        linux_value.integer = linux_value.integer == 2;
    } else if (opt->format == OPT_FLAG && linux_value.integer) {
        linux_value.integer = opt->true_value;
    }

    /* sooptcopyout reports bytes actually copied (zero for a NULL buffer). */
    if (size > capacity) size = capacity;
    ret = lsk_copy_bytes(optval, value, size);
    if (ret < 0) return sockopt_result(ret);
    return sockopt_result(lsk_copy_bytes(optlen, &size, sizeof(size)));
}

static int socket_name(int fd, void *addr, unsigned *len, int peer) {
    uint8_t laddr[128];
    unsigned int capacity, llen = sizeof(laddr);
    long r = sys3(peer ? SYS_getpeername : SYS_getsockname, fd, laddr, &llen);
    if (!r) r = lsk_copy_bytes(&capacity, len, sizeof(capacity));
    if (!r) r = copy_socket_name(addr, len, capacity, laddr, llen);
    return (int)socket_result(r);
}

int lsk_getsockname(int fd, void *addr, unsigned int *len) __asm__("_getsockname");
int lsk_getsockname(int fd, void *addr, unsigned int *len) {
    return socket_name(fd, addr, len, 0);
}
int lsk_getsockname_m(int fd, void *addr, unsigned int *len) __asm__("___getsockname");
int lsk_getsockname_m(int fd, void *addr, unsigned int *len) {
    return lsk_getsockname(fd, addr, len);
}

int lsk_getpeername(int fd, void *addr, unsigned int *len) __asm__("_getpeername");
int lsk_getpeername(int fd, void *addr, unsigned int *len) {
    return socket_name(fd, addr, len, 1);
}
int lsk_getpeername_m(int fd, void *addr, unsigned int *len) __asm__("___getpeername");
int lsk_getpeername_m(int fd, void *addr, unsigned int *len) {
    return lsk_getpeername(fd, addr, len);
}

int lsk_shutdown(int fd, int how) __asm__("_shutdown");
int lsk_shutdown(int fd, int how) {
    long ret = sys2(SYS_shutdown, fd, how);
    if (ret < 0) {
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    return 0;
}
