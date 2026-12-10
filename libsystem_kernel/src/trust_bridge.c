/* Freestanding op-8-only trust-bridge transport, CPX validator and worker launcher. */
#include "trust_bridge.h"
#include "svchost.h"
#include "gap_log.h"

#ifdef __linux__
#include <errno.h>
#include <pthread.h>
#include <sys/syscall.h>
#include <unistd.h>
static long tb_raw(long r) {
    return r == -1 ? -(long)errno : r;
}
#define tb_io(n, a, b, c, d, e, f) \
    tb_raw(syscall(SYS_##n, (long)(a), (long)(b), (long)(c), (long)(d), (long)(e), (long)(f)))
#else
#include "linux.h"
#ifndef SYS_accept4
#define SYS_accept4 242
#endif
#define tb_io(n, a, b, c, d, e, f) \
    sys6(SYS_##n, (long)(a), (long)(b), (long)(c), (long)(d), (long)(e), (long)(f))
#endif

struct tb_timespec {
    long sec;
    long nsec;
};

struct tb_pollfd {
    int fd;
    short events;
    short revents;
};

enum {
    TB_INSPECT_INVALID = 0,
    TB_INSPECT_OK = 1,
    TB_INSPECT_UNSUPPORTED_OP = 2,
    TB_INSPECT_LOCAL_REPLY = 3,
    TB_OP_TRUST_EVALUATE = 8,
    TB_OP_NETWORKING_ANALYTICS = 0x71, /* 23G90 _SecTrustReportNetworkingAnalytics (0x188ee14f4) */
    TB_OP_GET_EXCEPTION_RESET_COUNT = 0x76,
    TB_TAG = 0x54423831,  /* TB81 */
    TB_AUTH = 0x54504931  /* TPI1 */
};

static uint32_t tb_rd32_le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint32_t tb_get32_be(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static void tb_put32_be(uint8_t *p, uint32_t n) {
    p[0] = (uint8_t)(n >> 24);
    p[1] = (uint8_t)(n >> 16);
    p[2] = (uint8_t)(n >> 8);
    p[3] = (uint8_t)n;
}

int trust_bridge_equal(const char *a, const char *b) {
    if (!a || !b) return 0;
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

struct tb_reply_info {
    int is_error;
    int64_t value;
};

static int tb_inspect_kind(const struct trust_bridge_frame *f, int request,
                           uint32_t lengths[XW_MAX_DESCS], uint32_t *out_total,
                           uint64_t *operation_id, struct tb_reply_info *reply_info) {
    if (f->cpx < 20 || f->cpx > TRUST_BRIDGE_MAX || f->ool > 1 ||
        f->count > XW_MAX_DESCS - f->ool || tb_rd32_le(f->bytes + 8) != XW_TYPE_DICTIONARY) {
        return TB_INSPECT_INVALID;
    }
    if (request ? (f->msgid != TRUST_BRIDGE_CALL && f->msgid != XW_MSGH_ID_XPC)
                : f->msgid != XW_MSGH_ID_XPC_REPLY) {
        return TB_INSPECT_INVALID;
    }
    xw_reader r;
    if (xw_reader_init_data_lengths(&r, f->bytes, f->cpx, f->count, lengths)) {
        return TB_INSPECT_INVALID;
    }
    uint32_t total = f->cpx;
    for (unsigned i = 0; i < f->count; ++i) {
        if (lengths[i] > TRUST_BRIDGE_MAX - total) return TB_INSPECT_INVALID;
        total += lengths[i];
    }
    if (out_total) *out_total = total;
    xw_dict_iter it;
    const char *key;
    xw_value value;
    int operation = 0, unsupported = 0, local_reply = 0, error = 0, result = 0, next;
    if (xw_dict_iter_init(&r, &it)) return TB_INSPECT_INVALID;
    while ((next = xw_dict_next(&it, &key, &value)) == 1) {
        if (request && trust_bridge_equal(key, "auditToken")) return TB_INSPECT_INVALID;
        if (request && trust_bridge_equal(key, "operation")) {
            if (++operation != 1 || value.type != XW_TYPE_UINT64) return TB_INSPECT_INVALID;
            if (operation_id) *operation_id = value.u64;
            if (value.u64 == TB_OP_GET_EXCEPTION_RESET_COUNT || value.u64 == TB_OP_NETWORKING_ANALYTICS)
                local_reply = 1;
            else if (value.u64 != TB_OP_TRUST_EVALUATE) unsupported = 1;
        }
        if (!request && trust_bridge_equal(key, "error")) {
            xw_value domain, code;
            if (++error != 1 || xw_dict_find_v(&value, "domain", &domain) ||
                domain.type != XW_TYPE_STRING || xw_dict_find_v(&value, "code", &code) ||
                code.type != XW_TYPE_INT64) {
                return TB_INSPECT_INVALID;
            }
            if (reply_info) {
                reply_info->is_error = 1;
                reply_info->value = code.i64;
            }
        }
        if (!request && trust_bridge_equal(key, "result")) {
            if (++result != 1 || value.type != XW_TYPE_INT64 || value.i64 < 1 || value.i64 > 7) {
                return TB_INSPECT_INVALID;
            }
            if (reply_info) {
                reply_info->is_error = 0;
                reply_info->value = value.i64;
            }
        }
    }
    if (next != 0) return TB_INSPECT_INVALID;
    if (!request) return error + result == 1 ? TB_INSPECT_OK : TB_INSPECT_INVALID;
    if (operation != 1) return TB_INSPECT_INVALID;
    if (local_reply) return f->count == 0 ? TB_INSPECT_LOCAL_REPLY : TB_INSPECT_INVALID;
    return unsupported ? TB_INSPECT_UNSUPPORTED_OP : TB_INSPECT_OK;
}

int trust_bridge_inspect(struct trust_bridge_frame *f, int request) {
    return tb_inspect_kind(f, request, f->lengths, &f->total, NULL, NULL) == TB_INSPECT_OK;
}

int trust_bridge_unsupported_op(const struct trust_bridge_frame *f) {
    uint32_t lengths[XW_MAX_DESCS];
    uint64_t id;
    if (tb_inspect_kind(f, 1, lengths, NULL, &id, NULL) != TB_INSPECT_UNSUPPORTED_OP) return 0;
    /* All requests except trust evaluation stay local. Record only the
     * numeric operation, never the certificates, host or analytics values. */
    char line[] = "[trust-bridge] unsupported operation=0x0000000000000000\n";
    char detail[32];
    iosw_gap("xpc-msg", "com.apple.trustd", iosw_gap_num(detail, sizeof(detail), "operation:", id, 1), 0);
    for (unsigned i = 0; i < 16; ++i) {
        line[sizeof(line) - 3 - i] = "0123456789abcdef"[id & 15];
        id >>= 4;
    }
    (void)tb_io(write, 2, line, sizeof(line) - 1, 0, 0, 0);
    return 1;
}

/* Allowlisted static Apple SecTrust details check-key names (zero PII/secrets). */
static const char *const k_tb_detail_keys[] = {
    "AnchorTrusted",
    "HostName",
    "SSLHostname",
    "ValidPeriod",
    "TemporalValidity",
    "ValidityPeriodMaximums",
    "NotValidBefore",
    "NotValidAfter",
    "CertificateTransparency",
    "CTRequired",
    "MissingIntermediate",
    "ChainLength",
    "Revocation",
    "RevocationResponseRequired",
    "PolicyConstraints",
    "UsageConstraints",
    "KeyUsage",
    "ExtendedKeyUsage",
    "BasicConstraints",
    "Signature",
    "WeakSignature",
    "WeakKeySize",
    "WeakHash",
    "PinningRequired",
    "ValidRoot",
    "BlackListedLeaf",
    "GrayListedLeaf",
    "GrayListedKey",
    "IssuerName",
    "SubjectName",
};

_Static_assert(sizeof(k_tb_detail_keys) / sizeof(k_tb_detail_keys[0]) <= 32,
               "k_tb_detail_keys must fit in uint32_t seen bitmask");

static int tb_detail_key_index(const uint8_t *s, size_t len) {
    if (!s || len == 0) return -1;
    for (unsigned idx = 0; idx < sizeof(k_tb_detail_keys) / sizeof(k_tb_detail_keys[0]); ++idx) {
        const char *ref = k_tb_detail_keys[idx];
        size_t i = 0;
        while (i < len && ref[i] && (uint8_t)ref[i] == s[i]) ++i;
        if (i == len && ref[i] == '\0') return (int)idx;
    }
    return -1;
}

/* Decode one DER TLV inside [*pos_io, end). Strictly rejects indefinite
 * lengths, non-canonical long-form lengths, lengths >3 bytes (>16 MiB),
 * high-tag-number tags, and any length that overruns its parent end. */
static int tb_der_next_tlv(const uint8_t **pos_io, const uint8_t *end,
                           uint8_t *tag_out, const uint8_t **val_out,
                           size_t *val_len_out) {
    const uint8_t *p = *pos_io;
    if (!p || p >= end) return 0;
    uint8_t tag = *p++;
    if ((tag & 0x1fu) == 0x1fu) return 0;
    if (p >= end) return 0;
    uint8_t lb = *p++;
    size_t len = 0;
    if ((lb & 0x80u) == 0) {
        len = lb;
    } else {
        unsigned nbytes = lb & 0x7fu;
        if (nbytes == 0 || nbytes > 3u) return 0;
        if ((size_t)(end - p) < nbytes) return 0;
        if (p[0] == 0) return 0;
        for (unsigned i = 0; i < nbytes; ++i) len = (len << 8) | p[i];
        p += nbytes;
        if (len < 128u) return 0;
    }
    if (len > (size_t)(end - p)) return 0;
    *tag_out = tag;
    *val_out = p;
    *val_len_out = len;
    *pos_io = p + len;
    return 1;
}

static int tb_der_walk_dict(const uint8_t *p, const uint8_t *end,
                            uint32_t *seen, unsigned depth);

static int tb_der_walk_seq(const uint8_t *p, const uint8_t *end,
                           uint32_t *seen, unsigned depth) {
    if (depth >= 4u) return 1;
    unsigned count = 0;
    while (p < end && count < 32u) {
        uint8_t tag = 0;
        const uint8_t *val = NULL;
        size_t len = 0;
        if (!tb_der_next_tlv(&p, end, &tag, &val, &len)) return 0;
        if (tag == 0x31u) {
            if (!tb_der_walk_dict(val, val + len, seen, depth + 1u)) return 0;
        } else if (tag == 0x30u) {
            if (!tb_der_walk_seq(val, val + len, seen, depth + 1u)) return 0;
        }
        ++count;
    }
    return 1;
}

static int tb_der_walk_dict(const uint8_t *p, const uint8_t *end,
                            uint32_t *seen, unsigned depth) {
    if (depth >= 4u) return 1;
    unsigned entries = 0;
    while (p < end && entries < 128u) {
        uint8_t ptag = 0;
        const uint8_t *pval = NULL;
        size_t plen = 0;
        if (!tb_der_next_tlv(&p, end, &ptag, &pval, &plen)) return 0;
        if (ptag != 0x30u) {
            ++entries;
            continue;
        }
        const uint8_t *pp = pval;
        const uint8_t *pend = pval + plen;
        uint8_t ktag = 0, vtag = 0;
        const uint8_t *kval = NULL, *vval = NULL;
        size_t klen = 0, vlen = 0;
        if (!tb_der_next_tlv(&pp, pend, &ktag, &kval, &klen)) return 0;
        if (!tb_der_next_tlv(&pp, pend, &vtag, &vval, &vlen)) return 0;
        if (pp != pend) return 0;
        if (ktag == 0x0Cu) {
            int idx = tb_detail_key_index(kval, klen);
            if (idx >= 0) *seen |= (1u << (unsigned)idx);
        }
        if (vtag == 0x31u) {
            if (!tb_der_walk_dict(vval, vval + vlen, seen, depth + 1u)) return 0;
        } else if (vtag == 0x30u) {
            if (!tb_der_walk_seq(vval, vval + vlen, seen, depth + 1u)) return 0;
        }
        ++entries;
    }
    return 1;
}

/* Bounded, zero-alloc Apple der_plist parser for trustd op-8 `details`
 * (XW_TYPE_DATA). Walks outer 0x30 SEQUENCE of up to 32 0x31 SET dicts
 * (recursion depth capped at 4), matching only UTF8String (0x0C) keys
 * against k_tb_detail_keys. */
static void tb_der_detail_keys(const uint8_t *p, size_t n, uint32_t *seen) {
    if (!p || !n || !seen) return;
    const uint8_t *pos = p;
    const uint8_t *end = p + n;
    uint8_t tag = 0;
    const uint8_t *val = NULL;
    size_t len = 0;
    if (!tb_der_next_tlv(&pos, end, &tag, &val, &len)) return;
    if (tag != 0x30u || pos != end) return;
    uint32_t local = 0;
    if (!tb_der_walk_seq(val, val + len, &local, 0)) return;
    *seen |= local;
}

void trust_bridge_log_reply(const struct trust_bridge_frame *f) {
    uint32_t lengths[XW_MAX_DESCS];
    uint32_t total = 0;
    struct tb_reply_info info = {0, 0};
    if (!f || tb_inspect_kind(f, 0, lengths, &total, NULL, &info) != TB_INSPECT_OK) return;
    if (!info.is_error && (info.value == 1 || info.value == 4)) return;
    /* Record only the numeric trust result (plus allowlisted static check-key
     * names when present in details) or numeric error code; never log
     * hostnames, certificates, dates, error domains, userinfo, or arbitrary keys. */
    char line[192];
    const char *prefix = info.is_error ? "[trust-bridge] op=8 error="
                                       : "[trust-bridge] op=8 result=";
    unsigned n = 0;
    while (prefix[n]) {
        line[n] = prefix[n];
        ++n;
    }
    int64_t v = info.value;
    uint64_t mag;
    if (v < 0) {
        line[n++] = '-';
        mag = (uint64_t)(-(v + 1)) + 1ULL;
    } else {
        mag = (uint64_t)v;
    }
    char digits[24];
    unsigned d = 0;
    do {
        digits[d++] = (char)('0' + (mag % 10));
        mag /= 10;
    } while (mag);
    while (d) line[n++] = digits[--d];
    if (!info.is_error) {
        xw_reader r;
        xw_value details;
        if (xw_reader_init_data_lengths(&r, f->bytes, f->cpx, f->count, lengths) == 0 &&
            xw_dict_find(&r, "details", &details) == 0) {
            uint32_t seen = 0;
            uint8_t order[sizeof(k_tb_detail_keys) / sizeof(k_tb_detail_keys[0])];
            unsigned n_order = 0;
            if (details.type == XW_TYPE_DATA) {
                const uint8_t *der = NULL;
                size_t der_len = 0;
                if (details.ptr) {
                    der = details.ptr;
                    der_len = details.len;
                } else if (details.desc < f->count && total <= TRUST_BRIDGE_MAX) {
                    uint32_t off = f->cpx;
                    for (unsigned i = 0; i < details.desc; ++i) {
                        if (lengths[i] > total - off) {
                            off = total;
                            break;
                        }
                        off += lengths[i];
                    }
                    if (lengths[details.desc] <= total - off) {
                        der = f->bytes + off;
                        der_len = lengths[details.desc];
                    }
                }
                if (der && der_len > 0) {
                    tb_der_detail_keys(der, der_len, &seen);
                    for (unsigned idx = 0;
                         idx < sizeof(k_tb_detail_keys) / sizeof(k_tb_detail_keys[0]);
                         ++idx) {
                        if (seen & (1u << idx)) order[n_order++] = (uint8_t)idx;
                    }
                }
            } else if (details.type == XW_TYPE_ARRAY) {
                uint32_t arr_len = 0;
                if (xw_array_len_v(&details, &arr_len) == 0) {
                    for (uint32_t i = 0; i < arr_len && i < 32; ++i) {
                        xw_value elem;
                        if (xw_array_at_v(&details, i, &elem) != 0 ||
                            elem.type != XW_TYPE_DICTIONARY)
                            continue;
                        xw_dict_iter it;
                        if (xw_dict_iter_init_v(&elem, &it) != 0)
                            continue;
                        const char *k;
                        xw_value val;
                        while (xw_dict_next(&it, &k, &val) == 1) {
                            unsigned klen = 0;
                            while (k[klen]) ++klen;
                            int idx = tb_detail_key_index((const uint8_t *)k, klen);
                            if (idx >= 0 && !(seen & (1u << (unsigned)idx))) {
                                seen |= (1u << (unsigned)idx);
                                order[n_order++] = (uint8_t)idx;
                            }
                        }
                    }
                }
            }
            unsigned n_checks = 0;
            for (unsigned j = 0; j < n_order; ++j) {
                const char *name = k_tb_detail_keys[order[j]];
                unsigned name_len = 0;
                while (name[name_len]) ++name_len;
                const char *sep = n_checks == 0 ? " checks=" : ",";
                unsigned sep_len = n_checks == 0 ? 8u : 1u;
                if (n + sep_len + name_len + 1u <= sizeof(line)) {
                    for (unsigned s = 0; s < sep_len; ++s) line[n++] = sep[s];
                    for (unsigned s = 0; s < name_len; ++s) line[n++] = name[s];
                    ++n_checks;
                }
            }
        }
    }
    line[n++] = '\n';
    (void)tb_io(write, 2, line, n, 0, 0, 0);
}

/* Local zero-network reply for 23G90 _SecTrustGetExceptionResetCount (op=0x76).
 * Security's ___to_uint_error_request_block_invoke reads uint64 "status" (0)
 * and checks absence of "error"; also set "result" = uint64 0. */
static void tb_build_exception_reset_count_reply(struct trust_bridge_frame *f) {
    xw_builder b;
    xw_builder_init(&b, f->bytes, sizeof(f->bytes));
    xw_dict_begin(&b);
    xw_dict_add_uint64(&b, "result", 0);
    xw_dict_add_uint64(&b, "status", 0);
    xw_dict_end(&b);
    f->msgid = XW_MSGH_ID_XPC_REPLY;
    f->ool = f->count = 0;
    f->total = f->cpx = b.len;
}

/* Local reply for the TLS telemetry report (op=0x71): the reply block
 * (0x188ee1700) reads the bool "status" and nothing else. The event never
 * leaves the process: there is no analytics daemon to forward it to. */
static void tb_build_analytics_reply(struct trust_bridge_frame *f) {
    xw_builder b;
    xw_builder_init(&b, f->bytes, sizeof(f->bytes));
    xw_dict_begin(&b);
    xw_dict_add_bool(&b, "status", 1);
    xw_dict_end(&b);
    f->msgid = XW_MSGH_ID_XPC_REPLY;
    f->ool = f->count = 0;
    f->total = f->cpx = b.len;
}

void trust_bridge_error(struct trust_bridge_frame *f) {
    uint32_t lengths[XW_MAX_DESCS];
    uint64_t op = 0;
    if (f && tb_inspect_kind(f, 1, lengths, NULL, &op, NULL) == TB_INSPECT_LOCAL_REPLY) {
        if (op == TB_OP_GET_EXCEPTION_RESET_COUNT) {
            tb_build_exception_reset_count_reply(f);
            return;
        }
        if (op == TB_OP_NETWORKING_ANALYTICS) {
            tb_build_analytics_reply(f);
            return;
        }
    }
    xw_builder b;
    xw_builder_init(&b, f->bytes, sizeof(f->bytes));
    xw_dict_begin(&b);
    xw_dict_add_dict_begin(&b, "error");
    xw_dict_add_string(&b, "domain", "NSOSStatusErrorDomain");
    xw_dict_add_int64(&b, "code", -4);
    xw_dict_end(&b);
    xw_dict_end(&b);
    f->msgid = XW_MSGH_ID_XPC_REPLY;
    f->ool = f->count = 0;
    f->total = f->cpx = b.len;
}

int64_t trust_bridge_now(void) {
    struct tb_timespec ts;
    if (tb_io(clock_gettime, 1, &ts, 0, 0, 0, 0)) return -1;
    return (int64_t)ts.sec * 1000LL + (int64_t)ts.nsec / 1000000LL;
}

static long tb_transfer(int fd, uint8_t *p, uint32_t n, int send, int64_t end) {
    struct tb_pollfd pollfd = { fd, (short)(send ? 4 : 1), 0 };
    int64_t now;
    while ((now = trust_bridge_now()) >= 0 && now < end) {
        int64_t ms = end - now;
        struct tb_timespec ts = { (long)(ms / 1000), (long)((ms % 1000) * 1000000) };
        long r = tb_io(ppoll, &pollfd, 1, &ts, 0, 0, 0);
        if (r == -4) continue;
        if (r <= 0) return -1;
        long flags = 0x40 | (send ? 0x4000 : 0); /* MSG_DONTWAIT, MSG_NOSIGNAL */
        r = send ? tb_io(sendto, fd, p, n, flags, 0, 0)
                 : tb_io(recvfrom, fd, p, n, flags, 0, 0);
        if (r != -4 && r != -11) return r;
    }
    return -1;
}

static int tb_exact(int fd, uint8_t *p, uint32_t n, int send, int64_t end) {
    while (n) {
        long r = tb_transfer(fd, p, n, send, end);
        if (r <= 0) return 0;
        p += r;
        n -= (uint32_t)r;
    }
    return 1;
}

int trust_bridge_credential(int fd, uint32_t *pid, int64_t end) {
    uint8_t h[8];
    if (!tb_exact(fd, h, sizeof(h), 0, end) || tb_get32_be(h) != TB_AUTH) return 0;
    *pid = tb_get32_be(h + 4);
    uint32_t self = (uint32_t)tb_io(getpid, 0, 0, 0, 0, 0, 0);
    return *pid > 1 && *pid <= 0x7fffffff && *pid != self;
}

int trust_bridge_write_frame(int fd, struct trust_bridge_frame *f, int64_t end) {
    uint8_t h[32];
    tb_put32_be(h, TB_TAG);
    tb_put32_be(h + 4, (uint32_t)(f->id >> 32));
    tb_put32_be(h + 8, (uint32_t)f->id);
    tb_put32_be(h + 12, f->msgid);
    tb_put32_be(h + 16, f->ool);
    tb_put32_be(h + 20, f->count);
    tb_put32_be(h + 24, f->cpx);
    tb_put32_be(h + 28, f->total);
    return f->id && f->total <= TRUST_BRIDGE_MAX && tb_exact(fd, h, sizeof(h), 1, end) &&
           tb_exact(fd, f->bytes, f->total, 1, end) && tb_io(shutdown, fd, 1, 0, 0, 0, 0) == 0;
}

int trust_bridge_read_frame(int fd, struct trust_bridge_frame *f, int request, int64_t end) {
    uint8_t h[32];
    if (!tb_exact(fd, h, sizeof(h), 0, end) || tb_get32_be(h) != TB_TAG) return 0;
    f->id = ((uint64_t)tb_get32_be(h + 4) << 32) | tb_get32_be(h + 8);
    f->msgid = tb_get32_be(h + 12);
    f->ool = tb_get32_be(h + 16);
    f->count = tb_get32_be(h + 20);
    f->cpx = tb_get32_be(h + 24);
    uint32_t total = tb_get32_be(h + 28);
    return f->id && f->cpx <= total && total <= TRUST_BRIDGE_MAX &&
           tb_exact(fd, f->bytes, total, 0, end) && tb_transfer(fd, h, 1, 0, end) == 0 &&
           trust_bridge_inspect(f, request) && f->total == total;
}

void trust_bridge_close(int fd) {
    if (fd >= 0) (void)tb_io(close, fd, 0, 0, 0, 0, 0);
}

int trust_bridge_socket(const char *path, int64_t deadline) {
    struct {
        uint16_t family;
        char path[108];
    } addr;
    addr.family = 1; /* AF_UNIX */
    for (unsigned i = 0; i < sizeof(addr.path); ++i) addr.path[i] = 0;
    if (!path || *path != '/') return -1;
    unsigned n = 0;
    while (path[n]) {
        if (n == sizeof(addr.path) - 1) return -1;
        addr.path[n] = path[n];
        ++n;
    }
    /* AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK */
    int fd = (int)tb_io(socket, 1, 1 | 0x80000 | 0x800, 0, 0, 0, 0);
    if (fd < 0) return -1;
    for (long backoff = 1;;) {
        int64_t now = trust_bridge_now();
        if (now < 0 || now >= deadline) break;
        long r = tb_io(connect, fd, &addr, n + 3, 0, 0, 0);
        if (!r || r == -106 /* EISCONN */) return fd;
        if (r != -11 && r != -4) break;
        long ms = deadline - now < backoff ? (long)(deadline - now) : backoff;
        struct tb_timespec delay = {0, ms * 1000000};
        tb_io(nanosleep, &delay, 0, 0, 0, 0, 0);
        if (backoff < 16) backoff *= 2;
    }
    trust_bridge_close(fd);
    return -1;
}

/* Listening AF_UNIX stream socket for WebKit helper trust requests. */
int trust_bridge_listen(const char *path) {
    struct { uint16_t family; char path[108]; } addr;
    addr.family = 1;
    for (unsigned i = 0; i < sizeof(addr.path); ++i) addr.path[i] = 0;
    if (!path || *path != '/') return -1;
    unsigned n = 0;
    while (path[n]) {
        if (n == sizeof(addr.path) - 1) return -1;
        addr.path[n] = path[n];
        ++n;
    }
    int fd = (int)tb_io(socket, 1, 1 | 0x80000, 0, 0, 0, 0); /* blocking, CLOEXEC */
    if (fd < 0) return -1;
    (void)tb_io(unlinkat, -100, addr.path, 0, 0, 0, 0);
    if (tb_io(bind, fd, &addr, n + 3, 0, 0, 0) || tb_io(listen, fd, 16, 0, 0, 0, 0)) {
        trust_bridge_close(fd);
        return -1;
    }
    return fd;
}

/* Returns a nonblocking connection and its kernel-verified (SO_PEERCRED) PID. */
int trust_bridge_accept_peer(int server, uint32_t *pid) {
    long fd = tb_io(accept4, server, 0, 0, 0x80000 | 0x800, 0, 0);
    if (fd < 0) return (int)fd;
    struct { int32_t pid; uint32_t uid, gid; } cred = {0};
    uint32_t len = sizeof(cred);
    if (tb_io(getsockopt, fd, 1 /* SOL_SOCKET */, 17 /* SO_PEERCRED */, &cred, &len, 0) ||
        len != sizeof(cred) || cred.pid <= 1 || cred.uid != (uint32_t)tb_io(getuid, 0, 0, 0, 0, 0, 0)) {
        trust_bridge_close((int)fd);
        return -13;
    }
    *pid = (uint32_t)cred.pid;
    return (int)fd;
}

int trust_bridge_write_auth(int fd, uint32_t pid, int64_t end) {
    uint8_t h[8];
    tb_put32_be(h, TB_AUTH);
    tb_put32_be(h + 4, pid);
    return tb_exact(fd, h, sizeof(h), 1, end);
}

void trust_bridge_exit_group(int status) {
#ifdef __linux__
    _exit(status);
#else
    sys_exit_group(status);
#endif
}

int trust_bridge_parse_envelope(const mach_msg_header_t *h, uint32_t size, xw_envelope *e) {
    return xw_envelope_parse(h, size, e);
}

static int tb_svchost_fallback(xw_reader *r, xw_builder *b, void *ctx) {
    (void)ctx;
    if (r) {
        xw_value op, tok;
        if (xw_dict_find(r, "auditToken", &tok) == XW_ERR_NOT_FOUND &&
            xw_dict_find(r, "operation", &op) == XW_OK &&
            op.type == XW_TYPE_UINT64 &&
            op.u64 == TB_OP_GET_EXCEPTION_RESET_COUNT) {
            return xw_dict_begin(b) || xw_dict_add_uint64(b, "result", 0) ||
                   xw_dict_add_uint64(b, "status", 0) || xw_dict_end(b);
        }
        if (xw_dict_find(r, "auditToken", &tok) == XW_ERR_NOT_FOUND &&
            xw_dict_find(r, "operation", &op) == XW_OK && op.type == XW_TYPE_UINT64 &&
            op.u64 == TB_OP_NETWORKING_ANALYTICS)
            return xw_dict_begin(b) || xw_dict_add_bool(b, "status", 1) || xw_dict_end(b);
    }
    return xw_dict_begin(b) || xw_dict_add_dict_begin(b, "error") ||
           xw_dict_add_string(b, "domain", "NSOSStatusErrorDomain") ||
           xw_dict_add_int64(b, "code", -4) || xw_dict_end(b) || xw_dict_end(b);
}

int trust_bridge_register_service(mach_port_name_t *out_service) {
    if (svchost_lookup_port("com.apple.trustd")) return KERN_FAILURE;
    int rc = service_register("com.apple.trustd", tb_svchost_fallback);
    if (rc) return rc;
    mach_port_name_t svc = svchost_lookup_port("com.apple.trustd");
    if (!svc) return KERN_FAILURE;
    if (out_service) *out_service = svc;
    return KERN_SUCCESS;
}

#ifdef __linux__
static void *tb_pthread_entry(void *arg) {
    (void)arg;
    trust_bridge_worker();
    return NULL;
}

int trust_bridge_start_worker(void) {
    pthread_t t;
    return !pthread_create(&t, NULL, tb_pthread_entry, NULL) && !pthread_detach(t);
}

static void *tb_proxy_entry(void *arg) {
    (void)arg;
    trust_bridge_proxy();
    return NULL;
}

int trust_bridge_start_proxy(void) {
    pthread_t t;
    return !pthread_create(&t, NULL, tb_proxy_entry, NULL) && !pthread_detach(t);
}
#else
__asm__(
    ".text\n"
    ".p2align 2\n"
    "_trust_bridge_clone:\n"
    "    mov x2, #0\n"
    "    mov x3, #0\n"
    "    mov x4, #0\n"
    "    mov x8, #220\n"
    "    svc #0\n"
    "    cbz x0, 1f\n"
    "    ret\n"
    "1:  mov x29, #0\n"
    "    bl _lsk_thread_private_tsd\n"
    "    bl _trust_bridge_worker\n"
    "    mov x0, #0\n"
    "    mov x8, #93\n"
    "    svc #0\n"
);
extern long trust_bridge_clone(unsigned long flags, void *sp);
__asm__(
    ".text\n"
    ".p2align 2\n"
    "_trust_bridge_clone_proxy:\n"
    "    mov x2, #0\n"
    "    mov x3, #0\n"
    "    mov x4, #0\n"
    "    mov x8, #220\n"
    "    svc #0\n"
    "    cbz x0, 1f\n"
    "    ret\n"
    "1:  mov x29, #0\n"
    "    bl _lsk_thread_private_tsd\n"
    "    bl _trust_bridge_proxy\n"
    "    mov x0, #0\n"
    "    mov x8, #93\n"
    "    svc #0\n"
);
extern long trust_bridge_clone_proxy(unsigned long flags, void *sp);

int trust_bridge_start_proxy(void) {
    enum { TB_STACK = 256 * 1024 };
    void *p = sys_mmap(0, TB_STACK, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if ((uintptr_t)p >= (uintptr_t)-4095) return 0;
    if (trust_bridge_clone_proxy(0x50f00, (uint8_t *)p + TB_STACK) > 0) return 1;
    sys_munmap(p, TB_STACK);
    return 0;
}

int trust_bridge_start_worker(void) {
    enum { TB_STACK = 256 * 1024 };
    void *p = sys_mmap(0, TB_STACK, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if ((uintptr_t)p >= (uintptr_t)-4095) return 0;
    if (trust_bridge_clone(0x50f00, (uint8_t *)p + TB_STACK) > 0) return 1;
    sys_munmap(p, TB_STACK);
    return 0;
}
#endif
