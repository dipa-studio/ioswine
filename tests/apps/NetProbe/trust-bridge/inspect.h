/* Only this caller supplies the private data-only descriptor table and an
 * output buffer for logical lengths; ordinary XPC readers retain their ABI. */
#include "bridge.h"

enum { TB_INSPECT_INVALID = 0, TB_INSPECT_OK = 1, TB_INSPECT_UNSUPPORTED_OP = 2 };

static int tb_inspect_kind(const struct tb_frame *f, int request, uint32_t lengths[XW_MAX_DESCS],
                           uint32_t *out_total) {
    if (f->cpx < 20 || f->cpx > TB_MAX || f->ool > 1 || f->count > XW_MAX_DESCS - f->ool ||
        xw_rd32(f->bytes + 8) != XW_TYPE_DICTIONARY) return TB_INSPECT_INVALID;
    if (request ? (f->msgid != TB_CALL && f->msgid != XW_MSGH_ID_XPC) :
                  f->msgid != XW_MSGH_ID_XPC_REPLY) return TB_INSPECT_INVALID;
    xw_reader r;
    if (xw_reader_init_data_lengths(&r, f->bytes, f->cpx, f->count, lengths)) return TB_INSPECT_INVALID;
    uint32_t total = f->cpx;
    for (unsigned i = 0; i < f->count; ++i) {
        if (lengths[i] > TB_MAX - total) return TB_INSPECT_INVALID;
        total += lengths[i];
    }
    if (out_total) *out_total = total;
    xw_dict_iter it;
    const char *key;
    xw_value value;
    int operation = 0, unsupported = 0, error = 0, result = 0, next;
    if (xw_dict_iter_init(&r, &it)) return TB_INSPECT_INVALID;
    while ((next = xw_dict_next(&it, &key, &value)) == 1) {
        if (request && tb_equal(key, "auditToken")) return TB_INSPECT_INVALID;
        if (request && tb_equal(key, "operation")) {
            if (++operation != 1 || value.type != XW_TYPE_UINT64) return TB_INSPECT_INVALID;
            if (value.u64 != 8) unsupported = 1;
        }
        if (!request && tb_equal(key, "error")) {
            xw_value domain, code;
            if (++error != 1 || xw_dict_find_v(&value, "domain", &domain) || domain.type != XW_TYPE_STRING ||
                xw_dict_find_v(&value, "code", &code) || code.type != XW_TYPE_INT64) return TB_INSPECT_INVALID;
        }
        if (!request && tb_equal(key, "result")) {
            if (++result != 1 || value.type != XW_TYPE_INT64 || value.i64 < 1 || value.i64 > 7)
                return TB_INSPECT_INVALID;
        }
    }
    if (next != 0) return TB_INSPECT_INVALID;
    if (!request) return error + result == 1 ? TB_INSPECT_OK : TB_INSPECT_INVALID;
    if (operation != 1) return TB_INSPECT_INVALID;
    return unsupported ? TB_INSPECT_UNSUPPORTED_OP : TB_INSPECT_OK;
}

int tb_inspect(struct tb_frame *f, int request) {
    return tb_inspect_kind(f, request, f->lengths, &f->total) == TB_INSPECT_OK;
}

int tb_unsupported_op(const struct tb_frame *f) {
    uint32_t lengths[XW_MAX_DESCS];
    return tb_inspect_kind(f, 1, lengths, NULL) == TB_INSPECT_UNSUPPORTED_OP;
}

void tb_error(struct tb_frame *f) {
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
