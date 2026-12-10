/*
 * fakerb.c: fake RunningBoard service for ioswine (task 014 rework
 * of the task 004 service).
 *
 * Answers the RBSConnection side of the launch handshake for the app
 * process itself. The fake owns no daemon and no separate process:
 * the app process is the only process, so every handle, assertion
 * and state report describes it.
 *
 * Task 014 (real BSXPC wire): the dispatch is keyed by bsxpc_SEL
 * (see bsxpc_message_parse in bsxpc.h), not by the old "message"
 * key, and every reply echoes the request CID with CIDr=true when
 * the request carried one (see bsxpc_reply_build, via
 * rb_reply_begin). Arguments are looked up in bsxpc_context first,
 * then at the message root: the parameters moved into the context
 * in the real envelope. The connection handshake
 * (handshakeWithRequest:, measured on device 2026-11-12: Aidoku
 * sends RBS handshakeWithRequest: to the fake) is answered with the
 * process handle dict plus error 0; the exact reply shape is
 * [guess] (see rb_handshake).
 *
 * The "connect" reply rule applies here too: a message whose
 * msgh_id is 0x10000000 is one-way and gets NO reply, even when it
 * carries a reply port; a message with msgh_id 0x40000000 expects
 * a reply, and gets one. The rule is enforced in fakerb_process_msg
 * (via rb_dispatch setting ctx->no_reply). The svchost adapter path
 * never sees a msgh_id, so it cannot enforce the rule. See
 * fakerb.h for the full note and the live-path gap.
 *
 * Execution model: synchronous in the sender's thread as a kobject,
 * exactly like svchost.c. Two entry
 * points share one dispatch function:
 *   - rb_svchost_handler: the svchost handler registered by
 *     fakerb_init; svchost_process_msg owns the reply header and
 *     the never-drop-a-reply rule for this path.
 *   - fakerb_process_msg: a standalone kobject entry with the same
 *     shape as svchost_process_msg, for a dedicated ipc.c dispatch
 *     branch or for direct use by the host simulator.
 * Handlers are pure dict transforms. They run under ipc_lock held by
 * the dispatching thread, so they never call anything that takes
 * ipc_lock (no ipc_msg, no port allocate/destroy, no mach_msg), never
 * block, and never allocate. All state lives in the static tables
 * below.
 *
 * bsxpc usage note: the bs_settings_set_* helpers are used here as
 * field fillers for a dict the caller has already opened
 * (xw_dict_add_dict_begin), matching how the setters take a builder
 * plus a key. bsxpc_handle_build is NOT used that way: it writes a
 * complete standalone root dict, so rb_add_handle_fields writes the
 * handle fields one by one under the open dict instead (see there;
 * the simulator caught the mismatch on 2026-11-12). The audit
 * token in every handle is forged for the self pid (auid/euid 0,
 * pidversion 1, as the launchd shim already does for its trailer).
 *
 * Style: freestanding C, same as launchd.c / bks.c / svchost.c. No
 * libc. No unaligned reads; every read goes through the xpcwire
 * reader, which bounds-checks it. No wire-string literals: every
 * string comes from fakeboard_names.h (via the FAKERB_* aliases in
 * fakerb.h) or from bsxpc.h.
 */
#include "fakerb.h"
#include "lsd.h"
#include "svchost.h"
#include "bsxpc.h"
#include "linux.h"

/* Freestanding string helper. */
static int rb_strcmp(const char *s1, const char *s2) {
    while (*s1 && (*s1 == *s2)) {
        s1++;
        s2++;
    }
    return *(const unsigned char *)s1 - *(const unsigned char *)s2;
}

/* ------------------------------------------------------------------ */
/* Static state. No allocation; tables are fixed size.                 */
/* ------------------------------------------------------------------ */

static uint32_t g_rb_self_pid = 0;
static char g_rb_bundle_override[FAKERB_BUNDLE_ID_MAX];
static uint32_t g_rb_next_id = 1; /* monotonic id counter, never 0 */
static uint32_t g_rb_assertions[FAKERB_MAX_ASSERTIONS];
static uint32_t g_rb_assertion_count = 0;
static uint32_t g_rb_monitors[FAKERB_MAX_MONITORS];
static uint32_t g_rb_monitor_count = 0;
static int g_rb_inited = 0;

/* 082: helper launches. The hook pointer is set at runtime, never in
 * static data initializers. */
static fakerb_spawn_hook_fn g_rb_spawn_hook;
static void *g_rb_spawn_ctx;
static uint32_t g_rb_launch_seq;
static uint32_t g_rb_child_pid[FAKERB_LAUNCH_MAX_CHILDREN];
static uint32_t g_rb_child_assertion[FAKERB_LAUNCH_MAX_CHILDREN];
static int g_rb_child_count;

/* The BSXPC envelope keys, in bsxpc_envelope_keys field order. */
static const bsxpc_envelope_keys rb_env_keys = {
    .key_bsxpc = FAKERB_KEY_BSXPC,
    .key_context = FAKERB_KEY_CONTEXT,
    .key_cid = FAKERB_KEY_CID,
    .key_cidr = FAKERB_KEY_CIDR,
    .key_sel = FAKERB_KEY_SEL,
};

/* The handle key table, in bsxpc_handle_keys field order. */
static const bsxpc_handle_keys rb_handle_keys = {
    .key_pid = FAKERB_HANDLE_KEY_PID,
    .key_bundle_id = FAKERB_HANDLE_KEY_BUNDLE_ID,
    .key_audit_token = FAKERB_HANDLE_KEY_AUDIT_TOKEN,
    .key_is_running = FAKERB_HANDLE_KEY_IS_RUNNING,
    .key_is_foreground = FAKERB_HANDLE_KEY_IS_FOREGROUND,
    .key_is_valid = FAKERB_HANDLE_KEY_IS_VALID,
    .key_is_application = FAKERB_HANDLE_KEY_IS_APPLICATION,
};

/* Hand out the next id, skipping 0 (ids wrap only after ~4 billion
 * acquires, so a collision with a live id after a wrap is not a
 * practical concern in v1). */
static uint32_t rb_next_id(void) {
    uint32_t id = g_rb_next_id++;
    if (id == 0) id = g_rb_next_id++;
    return id;
}

static int rb_assertion_remove(uint32_t id) {
    uint32_t i;
    for (i = 0; i < g_rb_assertion_count; i++) {
        if (g_rb_assertions[i] == id) {
            g_rb_assertion_count--;
            g_rb_assertions[i] = g_rb_assertions[g_rb_assertion_count];
            return 1;
        }
    }
    return 0;
}

static int rb_monitor_remove(uint32_t id) {
    uint32_t i;
    for (i = 0; i < g_rb_monitor_count; i++) {
        if (g_rb_monitors[i] == id) {
            g_rb_monitor_count--;
            g_rb_monitors[i] = g_rb_monitors[g_rb_monitor_count];
            return 1;
        }
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Reply framing: minimal {"error": code} body, reply header, CID    */
/* echo.                                                               */
/* ------------------------------------------------------------------ */

/* Open a reply dict in the builder: when the request carried a CID,
 * write bsxpc_CID (same CID) and bsxpc_CIDr (true) via
 * bsxpc_reply_build (the dict is left OPEN for the caller to add
 * result fields and close with xw_dict_end); when it did not, open a
 * plain dict. The reply msgh_id (0x20000000) is set by the caller in
 * the Mach header, not here. Returns XW_OK or a negative XW_ERR_*. */
static int rb_reply_begin(xw_builder *b, const bsxpc_message *m) {
    if (m != NULL && m->has_cid) {
        return bsxpc_reply_build(b, &rb_env_keys, m->cid);
    }
    return xw_dict_begin(b);
}

static int rb_build_error_body(uint8_t *body, size_t cap, int64_t code,
                               uint32_t *out_len) {
    xw_builder b;
    if (xw_builder_init(&b, body, cap) != XW_OK) return -1;
    if (xw_dict_begin(&b) != XW_OK) return -1;
    if (xw_dict_add_int64(&b, FAKERB_KEY_ERROR, code) != XW_OK) return -1;
    if (xw_dict_end(&b) != XW_OK) return -1;
    *out_len = (uint32_t)xw_builder_len(&b);
    return 0;
}

/* Reply header (Lane A): msgh_id
 * 0x20000000, bits remote MOVE_SEND_ONCE / local 0 / voucher NULL,
 * remote = the request's reply port. The trailer (CTX msgh_context,
 * seqno, audit pid 1 / euid 0) is ipc.c's domain when it enqueues
 * this reply, not fakerb.c's. */
static void rb_fill_reply_header(uint8_t *reply_buf, uint32_t body_len,
                                 mach_port_name_t reply_port) {
    mach_msg_header_t *rep = (mach_msg_header_t *)reply_buf;
    rep->msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0);
    rep->msgh_size = sizeof(mach_msg_header_t) + body_len;
    rep->msgh_remote_port = reply_port;
    rep->msgh_local_port = MACH_PORT_NULL;
    rep->msgh_voucher_port = MACH_PORT_NULL;
    rep->msgh_id = SVCHOST_REPLY_MSGH_ID;
}

/* ------------------------------------------------------------------ */
/* Handle and state builders.                                          */
/* ------------------------------------------------------------------ */

static const char *rb_self_bundle_id(void) {
    if (g_rb_bundle_override[0]) return g_rb_bundle_override;
    const char *bundle_id = lsd_main_bundle_id();
    return bundle_id ? bundle_id : FAKERB_DEFAULT_BUNDLE_ID;
}

/* Fill a bsxpc_process_handle for the app process itself. */
static void rb_fill_self_handle(bsxpc_process_handle *h) {
    bsxpc_audit_token_forge(&h->audit, g_rb_self_pid);
    h->pid = g_rb_self_pid;
    h->bundle_id = rb_self_bundle_id();
    h->is_running = 1;
    h->is_foreground = 1;
    h->is_valid = 1;
    h->is_application = 1;
}

/* Add the handle fields into the innermost (already open) dict.
 * Caller opens the dict with xw_dict_add_dict_begin and closes it
 * with xw_dict_end. The fields are written one by one, using the
 * same rb_handle_keys table bsxpc_handle_build uses, so the two
 * shapes stay consistent. bsxpc_handle_build itself cannot be used
 * here: it writes a complete standalone root dict, and calling it
 * inside an already-open dict returns XW_ERR_BAD_TYPE and poisons
 * the builder (found by the host simulator on 2026-11-12: every
 * handle reply came back {"error": 12}). */
static int rb_add_handle_fields(xw_builder *b) {
    bsxpc_process_handle h;
    int r = XW_OK;
    rb_fill_self_handle(&h);
    if (r == XW_OK)
        r = xw_dict_add_uint64(b, rb_handle_keys.key_pid, h.pid);
    if (r == XW_OK && h.bundle_id != NULL)
        r = xw_dict_add_string(b, rb_handle_keys.key_bundle_id,
                               h.bundle_id);
    if (r == XW_OK)
        r = bsxpc_add_audit_token(b, rb_handle_keys.key_audit_token,
                                  &h.audit);
    if (r == XW_OK)
        r = xw_dict_add_bool(b, rb_handle_keys.key_is_running,
                             h.is_running);
    if (r == XW_OK)
        r = xw_dict_add_bool(b, rb_handle_keys.key_is_foreground,
                             h.is_foreground);
    if (r == XW_OK)
        r = xw_dict_add_bool(b, rb_handle_keys.key_is_valid, h.is_valid);
    if (r == XW_OK)
        r = xw_dict_add_bool(b, rb_handle_keys.key_is_application,
                             h.is_application);
    return r;
}

/* Add the process-state fields into the innermost (already open)
 * dict: the handle for self, taskState running, foreground, running,
 * not suspended, not terminating, and the visibility endowment
 * namespace the WebKit foreground check looks for. No asynchronous
 * push in v1: the subscription reply below carries this state once,
 * and the fake never pushes later changes. */
static int rb_add_state_fields(xw_builder *b) {
    int r = XW_OK;
    if (r == XW_OK) r = xw_dict_add_dict_begin(b, FAKERB_KEY_HANDLE);
    if (r == XW_OK) r = rb_add_handle_fields(b);
    if (r == XW_OK) r = xw_dict_end(b);
    if (r == XW_OK) r = bs_settings_set_uint(b, FAKERB_STATE_KEY_TASK_STATE,
                                             FAKERB_TASK_STATE_RUNNING_SCHEDULED);
    if (r == XW_OK) r = bs_settings_set_flag(b, FAKERB_STATE_KEY_IS_FOREGROUND, 1);
    if (r == XW_OK) r = bs_settings_set_flag(b, FAKERB_STATE_KEY_IS_RUNNING, 1);
    if (r == XW_OK) r = bs_settings_set_flag(b, FAKERB_STATE_KEY_IS_SUSPENDED, 0);
    if (r == XW_OK) r = bs_settings_set_flag(b, FAKERB_STATE_KEY_IS_TERMINATING, 0);
    if (r == XW_OK) r = bs_settings_set_int(b, FAKERB_STATE_KEY_LAST_EXIT_STATUS, 0);
    if (r == XW_OK) r = bs_settings_set_int(b, FAKERB_STATE_KEY_TERMINATION_REASON, 0);
    if (r == XW_OK) r = xw_dict_add_array_begin(b, FAKERB_STATE_KEY_ENDOWMENTS);
    if (r == XW_OK) r = xw_add_string(b, FAKERB_ENDOWMENT_VISIBILITY);
    if (r == XW_OK) r = xw_array_end(b);
    return r;
}

/* Build {"error": 0, "handle": {...self...}} into reply, echoing the
 * request CID with CIDr=true when it carried one. Returns 0 or
 * SVCHOST_ERR_NO_MEMORY if the reply did not fit. */
static int rb_reply_handle(const bsxpc_message *m, xw_builder *reply) {
    int r = rb_reply_begin(reply, m);
    if (r == XW_OK) r = xw_dict_add_int64(reply, FAKERB_KEY_ERROR, 0);
    if (r == XW_OK) r = xw_dict_add_dict_begin(reply, FAKERB_KEY_HANDLE);
    if (r == XW_OK) r = rb_add_handle_fields(reply);
    if (r == XW_OK) r = xw_dict_end(reply);
    if (r == XW_OK) r = xw_dict_end(reply);
    return (r == XW_OK) ? 0 : SVCHOST_ERR_NO_MEMORY;
}

/* Build {"error": 0} into reply, echoing the request CID with
 * CIDr=true when it carried one. Returns 0 or
 * SVCHOST_ERR_NO_MEMORY if the reply did not fit. */
static int rb_reply_ok(const bsxpc_message *m, xw_builder *reply) {
    int r = rb_reply_begin(reply, m);
    if (r == XW_OK) r = xw_dict_add_int64(reply, FAKERB_KEY_ERROR, 0);
    if (r == XW_OK) r = xw_dict_end(reply);
    return (r == XW_OK) ? 0 : SVCHOST_ERR_NO_MEMORY;
}

/* ------------------------------------------------------------------ */
/* Argument lookup. Arguments live in bsxpc_context in the real      */
/* envelope; a top-level key of the same name is accepted as a        */
/* fallback, in case the real encoding is flat rather than nested.   */
/* ------------------------------------------------------------------ */

static int rb_find_arg(const bsxpc_message *m, xw_reader *msg,
                       const char *key, xw_value *out) {
    if (m != NULL && m->has_ctx) {
        if (xw_dict_find_v(&m->ctx, key, out) == XW_OK) return XW_OK;
    }
    return xw_dict_find(msg, key, out);
}

static int rb_find_arg_uint64(const bsxpc_message *m, xw_reader *msg,
                              const char *key, uint64_t *out) {
    xw_value v;
    if (rb_find_arg(m, msg, key, &v) != XW_OK) return XW_ERR_NOT_FOUND;
    return xw_as_uint64(&v, out);
}

/* ------------------------------------------------------------------ */
/* Message handlers. Each returns 0 when the reply dict was built    */
/* in reply, or an error code the dispatcher turns into               */
/* {"error": code}. m is the parsed BSXPC envelope (CID echo source  */
/* and context lookup); msg is the reader for root-level fallback.   */
/* ------------------------------------------------------------------ */

static int rb_handle_for_predicate(const bsxpc_message *m, xw_reader *msg,
                                   xw_builder *reply) {
    /* The predicate (bundle id, job label, ...) is ignored: in
     * ioswine there is only the app process, so any predicate that
     * reaches us is answered with the self handle. */
    (void)msg;
    if (g_rb_self_pid == 0) return SVCHOST_ERR_UNKNOWN_MESSAGE;
    return rb_reply_handle(m, reply);
}

static int rb_handle_for_pid(const bsxpc_message *m, xw_reader *msg,
                             xw_builder *reply) {
    uint64_t pid = 0;
    if (rb_find_arg_uint64(m, msg, FAKERB_KEY_PID, &pid) != XW_OK)
        return SVCHOST_ERR_BAD_MESSAGE;
    if (g_rb_self_pid == 0 || pid != (uint64_t)g_rb_self_pid)
        return SVCHOST_ERR_UNKNOWN_MESSAGE;
    return rb_reply_handle(m, reply);
}

static int rb_states_for_predicate(const bsxpc_message *m, xw_reader *msg,
                                   xw_builder *reply) {
    (void)msg;
    if (g_rb_self_pid == 0) return SVCHOST_ERR_UNKNOWN_MESSAGE;
    {
        int r = rb_reply_begin(reply, m);
        if (r == XW_OK) r = xw_dict_add_int64(reply, FAKERB_KEY_ERROR, 0);
        if (r == XW_OK) r = xw_dict_add_array_begin(reply, FAKERB_KEY_STATES);
        if (r == XW_OK) r = xw_dict_begin(reply);
        if (r == XW_OK) r = rb_add_state_fields(reply);
        if (r == XW_OK) r = xw_dict_end(reply);
        if (r == XW_OK) r = xw_array_end(reply);
        if (r == XW_OK) r = xw_dict_end(reply);
        return (r == XW_OK) ? 0 : SVCHOST_ERR_NO_MEMORY;
    }
}

static int rb_acquire_assertion(const bsxpc_message *m, xw_reader *msg,
                                xw_builder *reply) {
    /* Target, attributes and explanation arguments are accepted and
     * ignored; the assertion descriptor format is [guess] and the
     * fake records only the id. */
    uint32_t id;
    (void)m;
    (void)msg;
    if (g_rb_assertion_count >= FAKERB_MAX_ASSERTIONS)
        return SVCHOST_ERR_NO_MEMORY;
    id = rb_next_id();
    g_rb_assertions[g_rb_assertion_count++] = id;
    {
        int r = rb_reply_begin(reply, m);
        if (r == XW_OK) r = xw_dict_add_int64(reply, FAKERB_KEY_ERROR, 0);
        if (r == XW_OK)
            r = xw_dict_add_uint64(reply, FAKERB_KEY_IDENTIFIER, id);
        if (r == XW_OK) r = xw_dict_end(reply);
        return (r == XW_OK) ? 0 : SVCHOST_ERR_NO_MEMORY;
    }
}

static int rb_invalidate_assertion(const bsxpc_message *m, xw_reader *msg,
                                   xw_builder *reply) {
    uint64_t id = 0;
    if (rb_find_arg_uint64(m, msg, FAKERB_KEY_IDENTIFIER, &id) != XW_OK)
        return SVCHOST_ERR_BAD_MESSAGE;
    /* Idempotent in effect: after this call the id is not held,
     * whether it was held before or not. An id that was never held
     * (or was already invalidated) still answers, with {"error": 1},
     * so the client learns it is gone. */
    if (!rb_assertion_remove((uint32_t)id))
        return SVCHOST_ERR_UNKNOWN_MESSAGE;
    return rb_reply_ok(m, reply);
}

static int rb_subscribe_state(const bsxpc_message *m, xw_reader *msg,
                              xw_builder *reply) {
    uint32_t id;
    (void)m;
    (void)msg;
    if (g_rb_monitor_count >= FAKERB_MAX_MONITORS)
        return SVCHOST_ERR_NO_MEMORY;
    id = rb_next_id();
    g_rb_monitors[g_rb_monitor_count++] = id;
    /* The reply carries the current state at once: running and
     * foreground. A real daemon would push later changes over the
     * connection; this fake never pushes. */
    {
        int r = rb_reply_begin(reply, m);
        if (r == XW_OK) r = xw_dict_add_int64(reply, FAKERB_KEY_ERROR, 0);
        if (r == XW_OK)
            r = xw_dict_add_uint64(reply, FAKERB_KEY_IDENTIFIER, id);
        if (r == XW_OK) r = xw_dict_add_dict_begin(reply, FAKERB_KEY_STATE);
        if (r == XW_OK) r = rb_add_state_fields(reply);
        if (r == XW_OK) r = xw_dict_end(reply);
        if (r == XW_OK) r = xw_dict_end(reply);
        return (r == XW_OK) ? 0 : SVCHOST_ERR_NO_MEMORY;
    }
}

static int rb_unsubscribe_state(const bsxpc_message *m, xw_reader *msg,
                                xw_builder *reply) {
    uint64_t id = 0;
    if (rb_find_arg_uint64(m, msg, FAKERB_KEY_IDENTIFIER, &id) != XW_OK)
        return SVCHOST_ERR_BAD_MESSAGE;
    if (!rb_monitor_remove((uint32_t)id))
        return SVCHOST_ERR_UNKNOWN_MESSAGE;
    return rb_reply_ok(m, reply);
}

/* handshakeWithRequest: (device 2026-11-12: Aidoku sends RBS
 * handshakeWithRequest: to the fake, with arguments
 * RBSHandshakeRequest, _assertionDescriptors, _savedEndowments).
 * The arguments are accepted, not validated, in v1: the fake has
 * nothing to negotiate, and the client only needs its process
 * handle back to proceed. The reply is the handle dict plus error
 * 0, with the CID echo (CIDr=true) when the request carried one.
 * The exact reply shape is [guess]: whether the real daemon returns
 * the handle under "handle", or a richer handshake response (state,
 * endowments, a handshake result object), is not measured yet; the
 * handle dict + error 0 is the minimal shape the client can use.
 * The three argument key names are not in fakeboard_names.h yet
 * (see the report); if a later change validates them, add them to
 * the table and read them here with rb_find_arg. */
static int rb_handshake(const bsxpc_message *m, xw_reader *msg,
                        xw_builder *reply) {
    (void)msg;
    if (g_rb_self_pid == 0) return SVCHOST_ERR_UNKNOWN_MESSAGE;
    return rb_reply_handle(m, reply);
}

/* Known message, unsupported in v1: launch and terminate requests,
 * process-death subscriptions, endowment saves. Answered, never
 * silent, so the client does not block on a dropped reply. */
static int rb_unsupported(const bsxpc_message *m, xw_reader *msg,
                          xw_builder *reply) {
    (void)m;
    (void)msg;
    (void)reply;
    return SVCHOST_ERR_UNKNOWN_MESSAGE;
}

/* ------------------------------------------------------------------ */
/* Dispatch. The bsxpc_SEL is the only match key, so a corrected     */
/* selector after verification is a one-line change in               */
/* fakeboard_names.h. No function-pointer table: arm64e signed       */
/* pointers in static data are not linkable with our ld64.lld        */
/* setup.                                                            */
/* ------------------------------------------------------------------ */

/* Per-request context. msgh_id / have_msgh_id come from the Mach
 * header (kobject path only); no_reply is set by rb_dispatch when
 * the msgh_id rule fires, and the caller sends no Mach reply. */
typedef struct {
    uint32_t msgh_id;   /* raw header msgh_id, when have_msgh_id */
    int have_msgh_id;   /* the caller supplied a msgh_id */
    int no_reply;       /* OUT: the msgh_id rule says send no reply */
} rb_req_ctx;

/* Dispatch one parsed message. Returns 0 when the reply dict was
 * built in reply, or an error code for {"error": code}. A message
 * with no bsxpc_SEL, and any selector not in the table, answers
 * {"error": 1}. When ctx->no_reply is set, the return value and the
 * builder content are ignored: the caller sends no Mach reply. */
static int rb_dispatch(xw_reader *msg, xw_builder *reply, rb_req_ctx *ctx) {
    bsxpc_message parsed;
    int pr = bsxpc_message_parse(msg, &rb_env_keys, &parsed);
    if (pr != XW_OK) return SVCHOST_ERR_BAD_MESSAGE;

    /* THE "connect" REPLY RULE (task 014; Lane A confirms it, see
     * fakerb.h). The incoming msgh_id is the reply-expectation
     * signal: 0x40000000 means a reply is expected, 0x10000000 means
     * the message is one-way and NO reply may be sent, even when it
     * carries a reply port. The dispatch below still runs when the
     * rule fires: its side effects (e.g. recording an assertion)
     * are not a reply, so they must happen. The caller sends no
     * Mach reply when ctx->no_reply is set, and ignores the built
     * reply and the return value. Any other msgh_id falls back to
     * the reply-port rule. The svchost adapter handler never sets
     * have_msgh_id, so the rule cannot fire there (see fakerb.h). */
    if (ctx->have_msgh_id && ctx->msgh_id == XW_MSGH_ID_XPC) {
        ctx->no_reply = 1;
    }

    if (!parsed.has_sel || parsed.sel == NULL)
        return SVCHOST_ERR_UNKNOWN_MESSAGE;
    if (rb_strcmp(parsed.sel, FAKERB_MSG_HANDSHAKE) == 0)
        return rb_handshake(&parsed, msg, reply);
    if (rb_strcmp(parsed.sel, FAKERB_MSG_HANDLE_FOR_PREDICATE) == 0)
        return rb_handle_for_predicate(&parsed, msg, reply);
    if (rb_strcmp(parsed.sel, FAKERB_MSG_HANDLE_FOR_PID) == 0)
        return rb_handle_for_pid(&parsed, msg, reply);
    if (rb_strcmp(parsed.sel, FAKERB_MSG_STATES_FOR_PREDICATE) == 0)
        return rb_states_for_predicate(&parsed, msg, reply);
    if (rb_strcmp(parsed.sel, FAKERB_MSG_ACQUIRE_ASSERTION) == 0)
        return rb_acquire_assertion(&parsed, msg, reply);
    if (rb_strcmp(parsed.sel, FAKERB_MSG_INVALIDATE_ASSERTION) == 0)
        return rb_invalidate_assertion(&parsed, msg, reply);
    if (rb_strcmp(parsed.sel, FAKERB_MSG_INVALIDATE_ASSERTION_ID) == 0)
        return rb_invalidate_assertion(&parsed, msg, reply);
    if (rb_strcmp(parsed.sel, FAKERB_MSG_SUBSCRIBE_STATE) == 0)
        return rb_subscribe_state(&parsed, msg, reply);
    if (rb_strcmp(parsed.sel, FAKERB_MSG_UNSUBSCRIBE_STATE) == 0)
        return rb_unsubscribe_state(&parsed, msg, reply);
    if (rb_strcmp(parsed.sel, FAKERB_MSG_EXECUTE_LAUNCH) == 0)
        return rb_unsupported(&parsed, msg, reply);
    if (rb_strcmp(parsed.sel, FAKERB_MSG_EXECUTE_TERMINATE) == 0)
        return rb_unsupported(&parsed, msg, reply);
    if (rb_strcmp(parsed.sel, FAKERB_MSG_SUBSCRIBE_DEATH) == 0)
        return rb_unsupported(&parsed, msg, reply);
    if (rb_strcmp(parsed.sel, FAKERB_MSG_SAVE_ENDOWMENT) == 0)
        return rb_unsupported(&parsed, msg, reply);
    return SVCHOST_ERR_UNKNOWN_MESSAGE;
}

/* ------------------------------------------------------------------ */
/* Native RBS wire (iOS 26.6.2): {"rbs_selector": sel,                 */
/* "rbs_argument_N": obj}, reply {"return-value": obj} decoded by      */
/* -[RBSXPCMessage ...] 0x18f00e8ac; error under "__RBSXPCError__"     */
/* 0x18f00e868. Objects are dicts with "bsx_class" (RBSXPC secure      */
/* coding); NSString is a plain xpc string, NSDictionary a plain xpc   */
/* dictionary of encoded values (_RBSXPCEncodeObjectForKey 0x18f0024e0).*/
/* ------------------------------------------------------------------ */

static void rb_log(const char *s) {
    size_t n = 0;
    while (s[n]) n++;
    (void)sys_write(2, s, n);
}

static void rb_log_uint(uint64_t v) {
    char buf[24];
    int i = (int)sizeof(buf);
    buf[--i] = 0;
    do {
        buf[--i] = (char)('0' + v % 10);
        v /= 10;
    } while (v && i > 0);
    rb_log(&buf[i]);
}

/* Re-encode one plain value (no ports, no OOL data) under key, or as
 * an array element when key is NULL. Used to echo the client's own
 * RBSProcessIdentity back in the handle it receives. */
static int rb_copy_value(xw_builder *b, const char *key, const xw_value *v, int depth) {
    int r;
    if (depth > 8) return XW_ERR_OVERFLOW;
    switch (v->type) {
    case XW_TYPE_NULL:
        return key ? xw_dict_add_null(b, key) : xw_add_null(b);
    case XW_TYPE_BOOL:
        return key ? xw_dict_add_bool(b, key, v->boolean) : xw_add_bool(b, v->boolean);
    case XW_TYPE_INT64:
        return key ? xw_dict_add_int64(b, key, v->i64) : xw_add_int64(b, v->i64);
    case XW_TYPE_UINT64:
        return key ? xw_dict_add_uint64(b, key, v->u64) : xw_add_uint64(b, v->u64);
    case XW_TYPE_DOUBLE:
        return key ? xw_dict_add_double(b, key, v->dbl) : xw_add_double(b, v->dbl);
    case XW_TYPE_DATE:
        return key ? xw_dict_add_date(b, key, v->i64) : xw_add_date(b, v->i64);
    case XW_TYPE_STRING:
        if (!v->ptr) return XW_ERR_BAD_TYPE;
        return key ? xw_dict_add_string(b, key, (const char *)v->ptr)
                   : xw_add_string(b, (const char *)v->ptr);
    case XW_TYPE_DATA:
        if (!v->ptr && v->len) return XW_ERR_BAD_TYPE;
        return key ? xw_dict_add_data(b, key, v->ptr, v->len) : xw_add_data(b, v->ptr, v->len);
    case XW_TYPE_UUID:
        if (!v->ptr) return XW_ERR_BAD_TYPE;
        return key ? xw_dict_add_uuid(b, key, v->ptr) : xw_add_uuid(b, v->ptr);
    case XW_TYPE_DICTIONARY: {
        xw_dict_iter it;
        const char *k = NULL;
        xw_value child;
        int n = 0;
        r = key ? xw_dict_add_dict_begin(b, key) : xw_dict_begin(b);
        if (r == XW_OK) r = xw_dict_iter_init_v(v, &it);
        while (r == XW_OK && (n = xw_dict_next(&it, &k, &child)) > 0)
            r = rb_copy_value(b, k, &child, depth + 1);
        if (r == XW_OK && n < 0) r = n;
        if (r == XW_OK) r = xw_dict_end(b);
        return r;
    }
    case XW_TYPE_ARRAY: {
        uint32_t count = 0;
        xw_value child;
        r = key ? xw_dict_add_array_begin(b, key) : xw_array_begin(b);
        if (r == XW_OK) r = xw_array_len_v(v, &count);
        for (uint32_t i = 0; r == XW_OK && i < count; i++) {
            r = xw_array_at_v(v, i, &child);
            if (r == XW_OK) r = rb_copy_value(b, NULL, &child, depth + 1);
        }
        if (r == XW_OK) r = xw_array_end(b);
        return r;
    }
    default:
        return XW_ERR_BAD_TYPE;
    }
}

static int rb_find_string_v(const xw_value *dict, const char *key, const char **out) {
    xw_value v;
    uint32_t len = 0;
    *out = NULL;
    if (xw_dict_find_v(dict, key, &v) != XW_OK) return XW_ERR_NOT_FOUND;
    return xw_as_string(&v, out, &len);
}

static int rb_is_class(const xw_value *dict, const char *cls) {
    const char *s = NULL;
    if (dict->type != XW_TYPE_DICTIONARY) return 0;
    return rb_find_string_v(dict, FAKERB_RBS_KEY_CLASS, &s) == XW_OK && s &&
           rb_strcmp(s, cls) == 0;
}

/* The decoded parts of one RBSLaunchRequest. */
typedef struct {
    xw_value identity;           /* _context._identity (dict) */
    fakerb_launch_spec spec;
} rb_launch_req;

static const char rb_not_webkit[] = "not a WebKit helper";

/* Parse rbs_argument_0. Returns 0, or a log reason for a refusal. */
static const char *rb_parse_launch(xw_reader *msg, rb_launch_req *lr) {
    xw_value arg, ctx, v;
    const char *s = NULL;
    const lsd_appex_info *h = NULL;
    uint64_t u = 0;
    if (xw_dict_find(msg, FAKERB_RBS_KEY_ARG0, &arg) != XW_OK ||
        !rb_is_class(&arg, "RBSLaunchRequest"))
        return "argument 0 is not an RBSLaunchRequest";
    if (xw_dict_find_v(&arg, "_context", &ctx) != XW_OK ||
        !rb_is_class(&ctx, "RBSLaunchContext"))
        return "request has no RBSLaunchContext";
    if (xw_dict_find_v(&ctx, "_identity", &lr->identity) != XW_OK ||
        lr->identity.type != XW_TYPE_DICTIONARY)
        return "launch context has no identity";
    /* RBSLaunchContext.bundleIdentifier when set; otherwise the opaque
     * identity (RBSExtensionProcessIdentity._extensionIdentity is a
     * dataRepresentation blob) is scanned for a helper id [unverified]. */
    if (rb_find_string_v(&ctx, "_bundleIdentifier", &s) == XW_OK && s)
        h = lsd_webkit_helper_lookup(s);
    if (!h) h = lsd_webkit_helper_find_in(ctx.body, ctx.body_len);
    if (!h) return rb_not_webkit;
    lr->spec.bundle_id = h->bundle_id;
    lr->spec.extension_point = h->extension_point;
    lr->spec.executable = h->executable;
    if (rb_find_string_v(&ctx, "__overrideExecutablePath", &s) == XW_OK)
        lr->spec.override_executable_path = s;
    if (xw_dict_find_v(&ctx, "_hostPid", &v) == XW_OK && xw_as_uint64(&v, &u) == XW_OK)
        lr->spec.host_pid = (uint32_t)u;
    if (xw_dict_find_v(&ctx, "_managedEndpointLaunchIdentifiers", &v) == XW_OK) {
        uint32_t count = 0;
        if (v.type != XW_TYPE_ARRAY || xw_array_len_v(&v, &count) != XW_OK)
            return "bad managed endpoint identifiers";
        if (count > FAKERB_LAUNCH_MAX_IDENTIFIERS) return "too many launch identifiers";
        for (uint32_t i = 0; i < count; i++) {
            xw_value item;
            uint32_t len = 0;
            if (xw_array_at_v(&v, i, &item) != XW_OK ||
                xw_as_string(&item, &s, &len) != XW_OK || !s || len < 2 ||
                len > FAKERB_LAUNCH_ID_MAX)
                return "bad launch identifier";
            lr->spec.launch_identifiers[lr->spec.n_launch_identifiers++] = s;
        }
    }
    return 0;
}

/* {"return-value": RBSProcessHandle, "assertion-identifier":
 *  RBSAssertionIdentifier, "managed-endpoint-by-launch-identifier":
 *  {id: RBSMachEndpoint}} as -[RBSConnection executeLaunchRequest:]
 * decodes it. RBSProcessHandle keys from initWithRBSXPCCoder:
 * (0x18f00e99c), RBSMachEndpoint keys "name"/"nonLaunching"/"port"
 * from initWithRBSXPCCoder: (0x18f0150a8), the port an xpc mach_send. */
static int rb_build_launch_reply(xw_builder *b, const rb_launch_req *lr,
                                 uint32_t pid, uint32_t assertion,
                                 const fakerb_launch_result *res) {
    int r = xw_builder_init(b, b->buf, b->cap);
    if (r == XW_OK) r = xw_dict_begin(b);
    if (r == XW_OK) r = xw_dict_add_dict_begin(b, FAKERB_RBS_KEY_RETURN_VALUE);
    if (r == XW_OK) r = xw_dict_add_string(b, FAKERB_RBS_KEY_CLASS, "RBSProcessHandle");
    if (r == XW_OK) r = rb_copy_value(b, "_identity", &lr->identity, 0);
    if (r == XW_OK) r = xw_dict_add_uint64(b, "_pid", pid);
    if (r == XW_OK) r = xw_dict_add_uint64(b, "_data", 0);
    if (r == XW_OK) r = xw_dict_end(b);
    if (r == XW_OK) r = xw_dict_add_dict_begin(b, FAKERB_RBS_KEY_ASSERTION_ID);
    if (r == XW_OK) r = xw_dict_add_string(b, FAKERB_RBS_KEY_CLASS, "RBSAssertionIdentifier");
    if (r == XW_OK) r = xw_dict_add_int64(b, "serverPid", (int64_t)g_rb_self_pid);
    if (r == XW_OK) r = xw_dict_add_int64(b, "clientPid", (int64_t)g_rb_self_pid);
    if (r == XW_OK) r = xw_dict_add_int64(b, "count", (int64_t)assertion);
    if (r == XW_OK) r = xw_dict_end(b);
    if (r == XW_OK && lr->spec.n_launch_identifiers) {
        r = xw_dict_add_dict_begin(b, FAKERB_RBS_KEY_MANAGED_ENDPOINTS);
        for (uint32_t i = 0; r == XW_OK && i < lr->spec.n_launch_identifiers; i++) {
            const char *id = lr->spec.launch_identifiers[i];
            r = xw_dict_add_dict_begin(b, id);
            if (r == XW_OK) r = xw_dict_add_string(b, FAKERB_RBS_KEY_CLASS, "RBSMachEndpoint");
            if (r == XW_OK) r = xw_dict_add_string(b, "name", id);
            if (r == XW_OK) r = xw_dict_add_bool(b, "nonLaunching", 0);
            if (r == XW_OK) r = xw_dict_add_mach_send(b, "port", res->endpoints[i],
                                                       res->endpoint_disposition);
            if (r == XW_OK) r = xw_dict_end(b);
        }
        if (r == XW_OK) r = xw_dict_end(b);
    }
    if (r == XW_OK) r = xw_dict_end(b);
    return r;
}

/* A nil response: RBSLaunchResponse.process stays nil, which is what
 * every launch got before 082 (an empty reply dict). */
static int rb_nil_reply(xw_builder *reply) {
    int r = xw_builder_init(reply, reply->buf, reply->cap);
    if (r == XW_OK) r = xw_dict_begin(reply);
    if (r == XW_OK) r = xw_dict_end(reply);
    return r == XW_OK ? 0 : SVCHOST_ERR_NO_MEMORY;
}

static int rb_execute_launch(xw_reader *msg, xw_builder *reply) {
    rb_launch_req lr;
    fakerb_launch_result res;
    const char *why;
    uint32_t assertion;
    const char *env[4];
    for (size_t i = 0; i < sizeof(lr); i++) ((uint8_t *)&lr)[i] = 0;
    for (size_t i = 0; i < sizeof(res); i++) ((uint8_t *)&res)[i] = 0;
    why = rb_parse_launch(msg, &lr);
    if (why == rb_not_webkit) {
        /* Nothing launches other processes (ShareSheet UI, view services,
         * app extensions). A nil response has neither a handle nor an
         * error, which -[FBProcess _bootstrapAndExec] treats as a fatal
         * inconsistency ("must have either a handle or an error"):
         * UIActivityViewController crashed the app. A dead reply right
         * makes RBS report a launch error instead. */
        rb_log("[fakerb] launch of a non-WebKit process refused with an error\n");
        return SVCHOST_NO_REPLY;
    }
    if (!lsd_webkit_helper_enabled()) return rb_nil_reply(reply);
    if (why) {
        rb_log("[webkit] fakerb: launch refused: ");
        rb_log(why);
        rb_log("\n");
        return rb_nil_reply(reply);
    }
    if (!g_rb_spawn_hook) {
        rb_log("[webkit] fakerb: no spawn hook for \"");
        rb_log(lr.spec.bundle_id);
        rb_log("\"\n");
        return rb_nil_reply(reply);
    }
    if (g_rb_child_count >= FAKERB_LAUNCH_MAX_CHILDREN ||
        g_rb_assertion_count >= FAKERB_MAX_ASSERTIONS) {
        rb_log("[webkit] fakerb: launch table full\n");
        return rb_nil_reply(reply);
    }
    /* Dry run with placeholder values: never start a child whose reply
     * cannot be delivered. */
    res.endpoint_disposition = XW_MSG_TYPE_MOVE_SEND;
    for (uint32_t i = 0; i < FAKERB_LAUNCH_MAX_IDENTIFIERS; i++) res.endpoints[i] = ~0ull;
    if (rb_build_launch_reply(reply, &lr, 0xffffffffu, 0xffffffffu, &res) != XW_OK) {
        rb_log("[webkit] fakerb: launch reply does not fit\n");
        return rb_nil_reply(reply);
    }
    for (size_t i = 0; i < sizeof(res); i++) ((uint8_t *)&res)[i] = 0;
    env[0] = "JavaScriptCoreUseJIT=0";
    env[1] = "JSC_useJIT=0";
    env[2] = "GIGACAGE_ENABLED=0";
    env[3] = 0;
    lr.spec.env = env;
    lr.spec.launch_seq = ++g_rb_launch_seq;
    if (g_rb_spawn_hook(g_rb_spawn_ctx, &lr.spec, &res) != 0 || res.pid == 0) {
        rb_log("[webkit] fakerb: spawn hook failed for \"");
        rb_log(lr.spec.bundle_id);
        rb_log("\"\n");
        return rb_nil_reply(reply);
    }
    for (uint32_t i = 0; i < lr.spec.n_launch_identifiers; i++) {
        if (res.endpoints[i] == 0) {
            rb_log("[webkit] fakerb: spawn hook returned no endpoint\n");
            return rb_nil_reply(reply);
        }
    }
    if (res.endpoint_disposition != XW_MSG_TYPE_COPY_SEND)
        res.endpoint_disposition = XW_MSG_TYPE_MOVE_SEND;
    assertion = rb_next_id();
    if (rb_build_launch_reply(reply, &lr, res.pid, assertion, &res) != XW_OK)
        return rb_nil_reply(reply); /* unreachable after the dry run */
    g_rb_assertions[g_rb_assertion_count++] = assertion;
    g_rb_child_pid[g_rb_child_count] = res.pid;
    g_rb_child_assertion[g_rb_child_count] = assertion;
    g_rb_child_count++;
    rb_log("[webkit] fakerb: launched \"");
    rb_log(lr.spec.bundle_id);
    rb_log("\" pid ");
    rb_log_uint(res.pid);
    rb_log("\n");
    return 0;
}

/* Answer a native rbs_selector message. *handled is 0 when the message
 * is not native RBS (the BSXPC dispatch then runs). */
static int rb_native_dispatch(xw_reader *msg, xw_builder *reply, int *handled) {
    xw_value v;
    const char *sel = 0;
    uint32_t sl = 0;
    int r;
    *handled = 0;
    if (xw_dict_find(msg, FAKERB_RBS_KEY_SELECTOR, &v) != XW_OK ||
        xw_as_string(&v, &sel, &sl) != XW_OK || !sel)
        return 0;
    *handled = 1;
    if (rb_strcmp(sel, FAKERB_RBS_SEL_EXECUTE_LAUNCH) == 0) {
        r = rb_execute_launch(msg, reply);
        if (bsxpc_trace_enabled()) {
            (void)sys_write(2, "[fakerb] native rbs reply: ", 27);
            (void)sys_write(2, sel, sl);
            (void)sys_write(2, "\n", 1);
        }
        return r;
    }
    r = xw_dict_begin(reply);
    if (rb_strcmp(sel, FAKERB_MSG_HANDSHAKE) == 0) {
        /* RBSHandshakeResponse initWithRBSXPCCoder 0x18f01d334: "_handle"
         * (RBSProcessHandle), success-/fail- keys/values optional. Handle fields
         * from -[RBSProcessHandle _fullEncode] 0x18f007cb8: _pid, _data, ... */
        if (r == XW_OK) r = xw_dict_add_dict_begin(reply, "return-value");
        if (r == XW_OK) r = xw_dict_add_string(reply, "bsx_class", "RBSHandshakeResponse");
        if (r == XW_OK) r = xw_dict_add_dict_begin(reply, "_handle");
        if (r == XW_OK) r = xw_dict_add_string(reply, "bsx_class", "RBSProcessHandle");
        if (r == XW_OK) r = xw_dict_add_dict_begin(reply, "_identity");
        /* -[RBSEmbeddedAppProcessIdentity initWithRBSXPCCoder:] 0x18f004e08 */
        if (r == XW_OK) r = xw_dict_add_string(reply, "bsx_class", "RBSEmbeddedAppProcessIdentity");
        if (r == XW_OK) r = xw_dict_add_string(reply, "_embeddedApplicationIdentifier", rb_self_bundle_id());
        if (r == XW_OK) r = xw_dict_end(reply);
        if (r == XW_OK) r = xw_dict_add_uint64(reply, "_pid", g_rb_self_pid);
        if (r == XW_OK) r = xw_dict_add_uint64(reply, "_data", 0);
        if (r == XW_OK) r = xw_dict_end(reply);
        if (r == XW_OK) r = xw_dict_end(reply);
    }
    else if (rb_strcmp(sel, "acquireAssertionWithDescriptor:error:") == 0) {
        /* -[RBSAssertionIdentifier initWithRBSXPCCoder:] 0x18f00e0a4: serverPid, clientPid, count */
        if (r == XW_OK) r = xw_dict_add_dict_begin(reply, "return-value");
        if (r == XW_OK) r = xw_dict_add_string(reply, "bsx_class", "RBSAssertionIdentifier");
        if (r == XW_OK) r = xw_dict_add_int64(reply, "serverPid", (int64_t)g_rb_self_pid);
        if (r == XW_OK) r = xw_dict_add_int64(reply, "clientPid", (int64_t)g_rb_self_pid);
        if (r == XW_OK) r = xw_dict_add_int64(reply, "count", (int64_t)rb_next_id());
        if (r == XW_OK) r = xw_dict_end(reply);
    }
    if (r == XW_OK) r = xw_dict_end(reply);
    if (bsxpc_trace_enabled()) {
        (void)sys_write(2, "[fakerb] native rbs reply: ", 27);
        (void)sys_write(2, sel, sl);
        (void)sys_write(2, "\n", 1);
    }
    return (r == XW_OK) ? 0 : SVCHOST_ERR_NO_MEMORY;
}

/* svchost handler adapter: svchost_process_msg owns the reply header
 * and the never-drop-a-reply rule on this path; all this adapter
 * does is log and dispatch. */
static int rb_svchost_handler(xw_reader *msg, xw_builder *reply,
                              void *ctx) {
    rb_req_ctx rctx;
    int handled = 0, r;
    (void)ctx;
    if (bsxpc_trace_enabled())
        (void)bsxpc_log_dict(msg, FAKERB_LOG_PREFIX);
    /* No Mach header reaches this handler, so no msgh_id is known
     * and the msgh_id rule cannot fire here: every message gets a
     * reply when svchost_process_msg sees a reply port. See
     * fakerb.h; the live-path gap is flagged in the report that
     * accompanies this file. */
    rctx.msgh_id = 0;
    rctx.have_msgh_id = 0;
    rctx.no_reply = 0;
    r = rb_native_dispatch(msg, reply, &handled);
    if (handled) return r;
    return rb_dispatch(msg, reply, &rctx);
}

/* ------------------------------------------------------------------ */
/* Public API.                                                         */
/* ------------------------------------------------------------------ */

int fakerb_init(void) {
    if (g_rb_inited) return KERN_SUCCESS;
    {
        int kr = svchost_register(FAKERB_SERVICE_NAME, rb_svchost_handler,
                                  NULL, NULL);
        if (kr != KERN_SUCCESS) return kr;
    }
    g_rb_inited = 1;
    return KERN_SUCCESS;
}

int fakerb_process_msg(const mach_msg_header_t *hdr, uint32_t send_size,
                       uint8_t *reply_buf, uint32_t max_reply_size,
                       uint32_t *out_reply_size) {
    mach_port_name_t reply_port;
    uint8_t *body;
    uint32_t body_cap;
    int one_way;
    int64_t err_code = 0;
    uint32_t body_len = 0;
    xw_desc descs[XW_MAX_DESCS];
    uint32_t ndescs = 0;
    if (!hdr || send_size < sizeof(mach_msg_header_t) || !reply_buf ||
        !out_reply_size) {
        return 0;
    }
    /* The smallest reply we can ever build is the 40-byte error dict,
     * so a smaller buffer cannot satisfy the never-drop-a-reply rule. */
    if (max_reply_size < sizeof(mach_msg_header_t) + 40) return 0;
    reply_port = hdr->msgh_local_port;
    body = reply_buf + sizeof(mach_msg_header_t);
    body_cap = max_reply_size - sizeof(mach_msg_header_t);
    /* One-way message (no reply port): run the handler for its side
     * effects, send nothing. */
    one_way = (reply_port == MACH_PORT_NULL);

    {
        xw_envelope env;
        xw_reader rd;
        if (xw_envelope_parse(hdr, send_size, &env) != XW_OK ||
            xw_reader_init(&rd, env.payload, env.payload_len,
                           env.descs, env.ndescs) != XW_OK) {
            err_code = SVCHOST_ERR_BAD_MESSAGE;
        } else {
            if (bsxpc_trace_enabled())
                (void)bsxpc_log_dict(&rd, FAKERB_LOG_PREFIX);
            {
                xw_builder b;
                if (xw_builder_init(&b, body, body_cap) != XW_OK) {
                    err_code = SVCHOST_ERR_NO_MEMORY;
                } else {
                    rb_req_ctx ctx;
                    int hr, native = 0;
                    /* Pass the msgh_id so rb_dispatch can enforce
                     * the "connect" reply rule (see there). */
                    ctx.msgh_id = hdr->msgh_id;
                    ctx.have_msgh_id = 1;
                    ctx.no_reply = 0;
                    hr = rb_native_dispatch(&rd, &b, &native);
                    if (!native) hr = rb_dispatch(&rd, &b, &ctx);
                    if (ctx.no_reply) {
                        /* The msgh_id rule fired: this message is
                         * one-way, so no Mach reply is sent at all,
                         * even though a reply port exists and a
                         * reply dict may have been built. The
                         * dispatch side effects stand. */
                        *out_reply_size = 0;
                        return 1;
                    }
                    if (hr == 0) {
                        body_len = (uint32_t)xw_builder_len(&b);
                        ndescs = b.ndescs;
                        for (uint32_t i = 0; i < ndescs; i++) descs[i] = b.descs[i];
                    } else {
                        err_code = hr;
                    }
                }
            }
        }
    }

    /* One-way message (msgh_id 0x10000000): no reply at all, even
     * when the message failed to parse and the dispatch (with its
     * ctx.no_reply rule) never ran, so no error reply may be built
     * for it either. Replying to a one-way message is what crashes
     * libxpc in its async-reply hook (lsk-notes section 18). The
     * dispatch's ctx.no_reply already covers the parse-success case;
     * this guard covers the parse-failure and builder-failure paths,
     * which reach here without it. */
    if (hdr->msgh_id == XW_MSGH_ID_XPC) {
        *out_reply_size = 0;
        return 1;
    }
    if (err_code == SVCHOST_NO_REPLY && !one_way) {
        /* Same as svchost: a bare send-once notification, no body. */
        rb_fill_reply_header(reply_buf, 0, reply_port);
        ((mach_msg_header_t *)reply_buf)->msgh_id = MACH_NOTIFY_SEND_ONCE;
        *out_reply_size = sizeof(mach_msg_header_t);
        return 1;
    }
    if (err_code != 0) {
        /* Handler error, malformed payload, or unknown message:
         * answer with {"error": code}. This path must not fail for a
         * reply that fits; the error dict is 40 bytes and the caller
         * was checked to have room for it above. */
        if (rb_build_error_body(body, body_cap, err_code, &body_len) != 0) {
            return 0;
        }
        ndescs = 0;
    }

    if (one_way) {
        *out_reply_size = 0;
        return 1;
    }

    /* Port values (082: the launch reply's RBSMachEndpoint "port") are
     * emitted as real port descriptors ahead of the body. */
    if (ndescs > 0) {
        if (xw_envelope_finish_reply(reply_port, reply_buf, max_reply_size, body_len,
                                     descs, ndescs, out_reply_size) == XW_OK)
            return 1;
        if (rb_build_error_body(body, body_cap, SVCHOST_ERR_NO_MEMORY, &body_len) != 0)
            return 0;
    }
    rb_fill_reply_header(reply_buf, body_len, reply_port);

    *out_reply_size = sizeof(mach_msg_header_t) + body_len;
    return 1;
}

void fakerb_set_self_pid(uint32_t pid) {
    g_rb_self_pid = pid;
}

void fakerb_set_self_bundle_id(const char *bundle_id) {
    size_t i = 0;
    if (!bundle_id || !*bundle_id) return;
    while (bundle_id[i] && i + 1 < sizeof(g_rb_bundle_override)) {
        g_rb_bundle_override[i] = bundle_id[i];
        i++;
    }
    g_rb_bundle_override[i] = '\0';
}

int fakerb_assertion_count(void) {
    return (int)g_rb_assertion_count;
}

int fakerb_assertion_valid(uint32_t id) {
    uint32_t i;
    for (i = 0; i < g_rb_assertion_count; i++) {
        if (g_rb_assertions[i] == id) return 1;
    }
    return 0;
}

void fakerb_set_spawn_hook(fakerb_spawn_hook_fn hook, void *ctx) {
    g_rb_spawn_hook = hook;
    g_rb_spawn_ctx = hook ? ctx : NULL;
}

int fakerb_launched_count(void) {
    return g_rb_child_count;
}

uint32_t fakerb_launched_pid(int idx) {
    return (idx >= 0 && idx < g_rb_child_count) ? g_rb_child_pid[idx] : 0;
}

uint32_t fakerb_launched_assertion(int idx) {
    return (idx >= 0 && idx < g_rb_child_count) ? g_rb_child_assertion[idx] : 0;
}
