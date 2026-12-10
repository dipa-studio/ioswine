/* libFuzzer harness for libsystem_kernel/src/xpcwire.c (+ bsxpc/nsxpc
 * decoders layered on it). Every XPC message an app's libxpc sends to an
 * emulated daemon goes through xw_envelope_parse + xw_reader_init.
 *
 * Input layout: byte 0 selects the mode, byte 1 the descriptor count.
 *   mode 0: xw_reader_init on bytes[2..] with synthetic descriptors, then
 *           walk the whole tree (dict iterate + find, array index, getters)
 *   mode 1: xw_envelope_parse on bytes[2..] as a Mach message; walk the
 *           inline body when there is one
 *   mode 2: mode 0 + bsxpc_message_parse + bsxpc action/handle parse
 *   mode 3: mode 0 + nsxpc_is_message / nsxpc_parse_request
 * Invariants checked (abort on violation): every ptr a getter returns lies
 * inside the input; string values are NUL terminated at ptr[len-1];
 * descriptor indices are < ndescs. */
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include "xpcwire.h"
#include "bsxpc.h"
#include "nsxpc.h"

static const uint8_t *g_lo, *g_hi;
static const bsxpc_envelope_keys FZ_KEYS = {
    "bsxpc", "bsxpc_context", "bsxpc_CID", "bsxpc_CIDr", "bsxpc_SEL",
};

static void in_input(const void *p, uint32_t len) {
    const uint8_t *q = p;
    if (!q) return;
    if (q < g_lo || q > g_hi || (uint64_t)(g_hi - q) < len) abort();
}

static void walk(const xw_value *v, uint32_t ndescs, int depth);

static void check_scalar(const xw_value *v, uint32_t ndescs) {
    int64_t i; uint64_t u; int b; double d; const char *s; uint32_t l, desc;
    const uint8_t *p;
    (void)xw_as_int64(v, &i); (void)xw_as_uint64(v, &u); (void)xw_as_bool(v, &b);
    (void)xw_as_double(v, &d); (void)xw_as_date(v, &i);
    if (xw_as_string(v, &s, &l) == XW_OK) {
        if (!l) abort();
        in_input(s, l);
        if (s[l - 1] != '\0') abort();
    }
    if (xw_as_data(v, &p, &l, &desc) == XW_OK) {
        if (p) in_input(p, l);
        else if (desc >= ndescs) abort();
    }
    if (xw_as_uuid(v, &p) == XW_OK) in_input(p, 16);
    if (xw_as_fd(v, &desc) == XW_OK && desc >= ndescs) abort();
    if (xw_as_mach_send(v, &desc) == XW_OK && desc >= ndescs) abort();
    if (xw_as_mach_recv(v, &desc) == XW_OK && desc >= ndescs) abort();
    if (xw_as_mach_send_once(v, &desc) == XW_OK && desc >= ndescs) abort();
    if (xw_as_shmem(v, &desc, &l) == XW_OK && desc >= ndescs) abort();
    if (xw_as_connection(v, &desc) == XW_OK && desc >= ndescs) abort();
    if (xw_as_endpoint(v, &desc) == XW_OK && desc >= ndescs) abort();
}

static void walk(const xw_value *v, uint32_t ndescs, int depth) {
    if (depth > XW_MAX_DEPTH + 2) abort(); /* reader promised max depth */
    check_scalar(v, ndescs);
    if (v->type == XW_TYPE_DICTIONARY) {
        xw_dict_iter it;
        if (xw_dict_iter_init_v(v, &it) != XW_OK) return;
        const char *key; xw_value child;
        int n = 0, rc;
        while ((rc = xw_dict_next(&it, &key, &child)) == 1) {
            in_input(key, 1);
            /* the key must be findable (first match wins, so only check presence) */
            xw_value again;
            if (xw_dict_find_v(v, key, &again) != XW_OK) abort();
            walk(&child, ndescs, depth + 1);
            if (++n > 100000) abort();
        }
        xw_value miss;
        (void)xw_dict_find_v(v, "bsxpc_SEL", &miss);
    } else if (v->type == XW_TYPE_ARRAY) {
        uint32_t len = 0;
        if (xw_array_len_v(v, &len) != XW_OK) return;
        for (uint32_t i = 0; i < len && i < 4096; i++) {
            xw_value child;
            if (xw_array_at_v(v, i, &child) != XW_OK) break;
            walk(&child, ndescs, depth + 1);
        }
        xw_value oob;
        if (xw_array_at_v(v, len, &oob) == XW_OK) abort();
    }
}

static void fuzz_reader(const uint8_t *buf, uint32_t len, uint32_t ndescs, int mode) {
    xw_desc descs[XW_MAX_DESCS];
    memset(descs, 0, sizeof(descs));
    for (uint32_t i = 0; i < XW_MAX_DESCS; i++) {
        descs[i].dtype = (i & 1) ? XW_DESC_OOL : XW_DESC_PORT;
        descs[i].disposition = XW_MSG_TYPE_MOVE_SEND;
        descs[i].obj = 0x1000 + i;
        descs[i].size = 64;
    }
    if (ndescs > XW_MAX_DESCS) ndescs = XW_MAX_DESCS;
    xw_reader r;
    if (xw_reader_init(&r, buf, len, ndescs ? descs : NULL, ndescs) != XW_OK) return;
    xw_value root;
    if (xw_reader_root(&r, &root) != XW_OK) return;
    walk(&root, ndescs, 0);
    if (mode == 2) {
        bsxpc_message m;
        if (bsxpc_message_parse(&r, &FZ_KEYS, &m) == XW_OK) {
            if (m.kind) in_input(m.kind, 1);
            if (m.sel) in_input(m.sel, 1);
            if (m.has_ctx) walk(&m.ctx, ndescs, 1);
        }
    } else if (mode == 3) {
        if (nsxpc_is_message(&r)) {
            nsxpc_request_t req;
            if (nsxpc_parse_request(&r, &req) == 0) {
                if (memchr(req.selector, 0, sizeof(req.selector)) == NULL) abort();
                if (memchr(req.question, 0, sizeof(req.question)) == NULL) abort();
            }
        }
    }
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size < 2 || size > (1u << 20)) return 0;
    int mode = data[0] & 3;
    uint32_t nd = data[1] % (XW_MAX_DESCS + 1);
    /* copy into an exact-size heap buffer so ASan sees any overread */
    size_t n = size - 2;
    uint8_t *buf = malloc(n ? n : 1);
    memcpy(buf, data + 2, n);
    g_lo = buf; g_hi = buf + n;
    if (mode == 1) {
        xw_envelope env;
        if (xw_envelope_parse(buf, (uint32_t)n, &env) == XW_OK) {
            if (env.ndescs > XW_MAX_DESCS) abort();
            if (!env.body_is_ool && env.payload) {
                in_input(env.payload, env.payload_len);
                fuzz_reader(env.payload, env.payload_len, env.ndescs, 0);
            }
        }
    } else {
        fuzz_reader(buf, (uint32_t)n, nd, mode);
    }
    free(buf);
    return 0;
}
