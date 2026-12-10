/* Private replacement for launchd.o. Compile with the entry point renamed;
 * ipc.o and its receive-right allocation/copyout paths are unchanged. */
#include "ipc.h"
static int trust_launch_handle(const mach_msg_header_t *, uint32_t, uint8_t *, uint32_t, uint32_t *);
#include "launchd.h"

extern const char *lsk_getenv(const char *name);
static enum { INITIAL, OFF, OBSERVE, DECLARE } mode;
static const char trustd_name[] = "com.apple.trustd";

static const char *declared_name(void) {
    return mode == DECLARE ? trustd_name : LAUNCHD_TEST_LISTENER;
}

/* Change the one MachServices declaration, not the input name, dictionary,
 * routine, error or disposition. No second registration table or listener. */
#undef LAUNCHD_TEST_LISTENER
#define LAUNCHD_TEST_LISTENER declared_name()
#include "launchd.c"
#undef launchd_process_msg

static int is_trustd_request(const mach_msg_header_t *hdr, uint32_t size) {
    xw_envelope env;
    xw_reader r;
    xw_value v;
    const char *name;
    uint32_t len;
    return xw_envelope_parse(hdr, size, &env) == XW_OK && !env.body_is_ool &&
           xw_reader_init(&r, env.payload, env.payload_len, env.descs, env.ndescs) == XW_OK &&
           xw_dict_find(&r, "name", &v) == XW_OK && xw_as_string(&v, &name, &len) == XW_OK &&
           len == sizeof(trustd_name) && ld_strcmp(name, trustd_name) == 0;
}

/* All calls, including the mode latch and the live-state sample, are under
 * ipc_lock. Only fixed receipt strings are emitted; no request data or OOL. */
int launchd_process_msg(const mach_msg_header_t *hdr, uint32_t size, uint8_t *buf,
                        uint32_t cap, uint32_t *out_size) {
    static int observed_live;
    if (mode == INITIAL) {
        const char *flag = lsk_getenv("IOSWINE_TRUST_LAUNCH");
        mode = OFF;
        if (flag && ld_strcmp(flag, "observe") == 0) {
            mode = OBSERVE;
            ld_print_str("[trust-launch] observe: stock declaration\n");
        } else if (flag && ld_strcmp(flag, "declare") == 0) {
            mode = DECLARE;
            ld_print_str("[trust-launch] declare: helper-local listener\n");
        }
    }
    if (mode == DECLARE && !observed_live && ipc_launchd_listener_lookup_locked()) {
        observed_live = 1;
        ld_print_str("[trust-launch] listener receive right live\n");
    }

    int built = trust_launch_handle(hdr, size, buf, cap, out_size);
    if (mode == OFF || !hdr || size < sizeof(*hdr)) return built;
    unsigned routine = hdr->msgh_id & 0xffffffu;
    if ((routine != LAUNCHD_ROUTINE_XPC_CHECKIN && routine != LAUNCHD_ROUTINE_CHECKIN) ||
        !is_trustd_request(hdr, size)) return built;

    xw_envelope env;
    xw_reader r;
    xw_value v;
    int64_t error;
    if (!built || xw_envelope_parse(buf, *out_size, &env) != XW_OK || env.body_is_ool ||
        xw_reader_init(&r, env.payload, env.payload_len, env.descs, env.ndescs) != XW_OK ||
        xw_dict_find(&r, "error", &v) != XW_OK || xw_as_int64(&v, &error) != XW_OK) {
        ld_print_str("[trust-launch] check-in: no decodable reply\n");
    } else if (routine == LAUNCHD_ROUTINE_CHECKIN && error == 124) {
        ld_print_str("[trust-launch] 0xce: error 124\n");
    } else if (routine == LAUNCHD_ROUTINE_XPC_CHECKIN && error == 124) {
        ld_print_str("[trust-launch] 0x325: error 124\n");
    } else if (routine == LAUNCHD_ROUTINE_XPC_CHECKIN && error == 16) {
        ld_print_str("[trust-launch] 0x325: busy\n");
    } else if (routine == LAUNCHD_ROUTINE_XPC_CHECKIN && error == 0 && env.ndescs == 1 &&
               env.descs[0].disposition == MACH_MSG_TYPE_MOVE_RECEIVE) {
        ld_print_str("[trust-launch] 0x325: MOVE_RECEIVE reply built\n");
    } else {
        ld_print_str("[trust-launch] check-in: other reply\n");
    }
    return built;
}
