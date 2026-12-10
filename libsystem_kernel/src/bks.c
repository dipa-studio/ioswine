#include "bks.h"
#include "screen_geometry.h"
#include "launchd.h"
#include "linux.h"
#include "svchost.h"
#include "xpcwire.h"
#include <stdint.h>
#include <stddef.h>

extern int g_ipc_trace;

/* Freestanding string helpers */
static size_t bks_strlen(const char *s) {
    size_t len = 0;
    while (s[len]) len++;
    return len;
}

static void bks_print_str(const char *s) {
    if (!s) return;
    sys_write(2, s, bks_strlen(s));
}

static void bks_print_uint(uint64_t val) {
    char buf[32];
    int idx = 31;
    buf[idx--] = '\0';
    if (val == 0) {
        buf[idx--] = '0';
    } else {
        while (val > 0) {
            buf[idx--] = '0' + (val % 10);
            val /= 10;
        }
    }
    bks_print_str(&buf[idx + 1]);
}

/* 60-byte MIG reply structure for BKSDisplayGetMainScreenInfo */
typedef struct {
    mach_msg_header_t Head;      /* 24 bytes */
    NDR_record_t      NDR;       /* 8 bytes */
    kern_return_t     RetCode;   /* 4 bytes (offset 32) */
    float             width;     /* 4 bytes (offset 36) */
    float             height;    /* 4 bytes (offset 40) */
    float             scale;     /* 4 bytes (offset 44) */
    float             rotation;  /* 4 bytes (offset 48) */
    uint32_t          flagE;     /* 4 bytes (offset 52) */
    uint32_t          flagF;     /* 4 bytes (offset 56) */
} bks_display_reply_t;

static int cas_env_on(const char *name) {
    const char *v = lsk_getenv(name);
    return v && v[0] == '1' && !v[1];
}

int cas_display_enabled(void) {
    /* The snapshot launcher uses FrontBoard for the display and local UIKit
     * contexts. Do not advertise a compositor to remote-context clients. */
    int layers = cas_env_on("IOSWINE_CA_LAYERS");
    return (layers || cas_env_on("IOSWINE_SNAPSHOT")) && cas_env_on("IOSWINE_RENDERS_LOCALLY") &&
           cas_env_on("IOSWINE_FAKEBOARD") && (layers || !cas_env_on("IOSWINE_CARENDER")) &&
           !lsk_getenv("CA_FORCE_LOCAL_SERVER");
}

/* Use launchd's existing dynamic bootstrap registry. Dispatch the internal
 * registration directly while holding ipc_lock: no recursive ipc_msg, reply
 * port or change to the send count that triggers snapshot_init. */
int cas_display_register_locked(mach_port_name_t service) {
    xw_builder b;
    uint8_t dict[128];
    union { mach_msg_header_t head; uint8_t bytes[192]; } msg;
    xw_envelope env = {0};
    uint32_t size;
    if (xw_builder_init(&b, dict, sizeof(dict)) || xw_dict_begin(&b) ||
        xw_dict_add_string(&b, "name", CAS_DISPLAY_SERVICE) ||
        xw_dict_add_mach_send(&b, "port", service, MACH_MSG_TYPE_COPY_SEND) ||
        xw_dict_end(&b) || xw_envelope_build_reply(&env, msg.bytes, sizeof(msg),
            dict, xw_builder_len(&b), b.descs, b.ndescs, &size)) return 0;
    msg.head.msgh_bits = MACH_MSGH_BITS_COMPLEX | MACH_MSG_TYPE_COPY_SEND;
    msg.head.msgh_remote_port = SVCHOST_BOOTSTRAP_PORT;
    msg.head.msgh_id = XW_MSGH_ID_XPC | LAUNCHD_ROUTINE_REGISTER;
    union { mach_msg_header_t head; uint8_t bytes[96]; } reply;
    uint32_t reply_size = 0;
    xw_reader reader;
    xw_value v;
    int64_t error;
    return launchd_process_msg(&msg.head, size, reply.bytes, sizeof(reply), &reply_size) &&
           xw_envelope_parse(reply.bytes, reply_size, &env) == XW_OK &&
           xw_reader_init(&reader, env.payload, env.payload_len, env.descs, env.ndescs) == XW_OK &&
           xw_dict_find(&reader, "error", &v) == XW_OK && xw_as_int64(&v, &error) == XW_OK && !error;
}

/* bplist00: object 0 is an empty array at offset 8. One-byte offset and
 * reference widths, one object, root 0, offset table at 9 (big endian). */
static const uint8_t cas_empty_displays[42] = {
    'b','p','l','i','s','t','0','0', 0xa0, 8,
    [16] = 1, [17] = 1, [25] = 1, [41] = 9,
};

#pragma pack(push, 4)
typedef struct {
    mach_msg_base_t base;
    mach_msg_ool_descriptor_t plist;
    NDR_record_t ndr;
    uint32_t byte_count;
} cas_displays_reply_t;
#pragma pack(pop)
_Static_assert(offsetof(cas_displays_reply_t, plist) == 28 &&
               offsetof(cas_displays_reply_t, ndr) == 44 &&
               sizeof(cas_displays_reply_t) == 56, "23G90 _CASGetDisplays reply");

int cas_display_process_msg(const mach_msg_header_t *hdr, uint32_t send_size,
                            uint8_t *reply_buf, uint32_t max_reply_size,
                            uint32_t *out_reply_size) {
    if (!hdr || send_size < sizeof(*hdr) || !reply_buf || !out_reply_size) return 0;
    mach_msg_header_t head = {
        .msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0),
        .msgh_remote_port = hdr->msgh_local_port,
        .msgh_id = (uint32_t)hdr->msgh_id + 100u,
    };
    const NDR_record_t ndr = { .int_rep = 1 };
    int error = -301; /* MIG_BAD_ID */
    if (hdr->msgh_id == CAS_GET_DISPLAYS) {
        /* mach_msg supplies the send size out of band. This client actually
         * leaves msgh_size zero in the original userspace buffer. */
        if (send_size != 36 || (hdr->msgh_bits & MACH_MSGH_BITS_COMPLEX)) {
            error = -304; /* MIG_BAD_ARGUMENTS */
        } else {
            uint32_t selector;
            __builtin_memcpy(&selector, (const uint8_t *)hdr + 32, sizeof(selector));
            error = selector ? KERN_FAILURE : KERN_SUCCESS;
        }
    }
    if (error) {
        if (max_reply_size < sizeof(mig_reply_error_t)) return 0;
        head.msgh_size = sizeof(mig_reply_error_t);
        mig_reply_error_t reply = {head, ndr, error};
        __builtin_memcpy(reply_buf, &reply, sizeof(reply));
    } else {
        if (max_reply_size < sizeof(cas_displays_reply_t)) return 0;
        head.msgh_size = sizeof(cas_displays_reply_t);
        head.msgh_bits |= MACH_MSGH_BITS_COMPLEX;
        cas_displays_reply_t reply = {
            .base = {head, {1}},
            .plist = {.address = (uintptr_t)cas_empty_displays, .deallocate = 1,
                      .copy = 1, .type = MACH_MSG_OOL_DESCRIPTOR, .size = sizeof(cas_empty_displays)},
            .ndr = ndr, .byte_count = sizeof(cas_empty_displays),
        };
        __builtin_memcpy(reply_buf, &reply, sizeof(reply));
        if (g_ipc_trace) bks_print_str("[cas] GetDisplays 40231 -> empty display list\n");
    }
    *out_reply_size = head.msgh_size;
    return 1;
}

/* Process incoming message on com.apple.backboard.display.services kobject port */
int bks_display_process_msg(const mach_msg_header_t *hdr, uint32_t send_size,
                            uint8_t *reply_buf, uint32_t max_reply_size,
                            uint32_t *out_reply_size) {
    if (!hdr || send_size < sizeof(mach_msg_header_t)) return 0;

    if (hdr->msgh_id == BKS_DISPLAY_MIG_GET_MAIN_SCREEN_INFO) {
        if (max_reply_size < sizeof(bks_display_reply_t)) return 0;
        bks_display_reply_t *rep = (bks_display_reply_t *)reply_buf;

        rep->Head.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0);
        rep->Head.msgh_size = sizeof(bks_display_reply_t);
        rep->Head.msgh_remote_port = hdr->msgh_local_port;
        rep->Head.msgh_local_port = MACH_PORT_NULL;
        rep->Head.msgh_voucher_port = MACH_PORT_NULL;
        rep->Head.msgh_id = BKS_DISPLAY_MIG_REPLY_BASE;

        rep->NDR.mig_vers = 0;
        rep->NDR.if_vers = 0;
        rep->NDR.reserved1 = 0;
        rep->NDR.mig_encoding = 0;
        rep->NDR.int_rep = 1; /* NDR little-endian */
        rep->NDR.char_rep = 0;
        rep->NDR.float_rep = 0;
        rep->NDR.reserved2 = 0;

        rep->RetCode = 0;
        screen_geometry_t g = screen_geometry(lsk_getenv("IOSWINE_SCREEN"));
        rep->width = (float)g.width_px;
        rep->height = (float)g.height_px;
        rep->scale = (float)g.scale;
        rep->rotation = FB_DISPLAY_ROTATION;
        rep->flagE = 0;
        rep->flagF = 0;

        if (g_ipc_trace) {
            bks_print_str("[bks] display_services msg id=6001012 width=");
            bks_print_uint((uint64_t)g.width_px);
            bks_print_str(" height=");
            bks_print_uint((uint64_t)g.height_px);
            bks_print_str(" scale=");
            bks_print_uint((uint64_t)g.scale);
            bks_print_str(" -> reply size=60\n");
        }

        *out_reply_size = sizeof(bks_display_reply_t);
        return 1;
    } else {
        /* Unknown MIG id: reply MIG_BAD_ID (-301) like a real MIG server */
        if (max_reply_size < sizeof(mig_reply_error_t)) return 0;
        mig_reply_error_t *rep = (mig_reply_error_t *)reply_buf;

        rep->Head.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0);
        rep->Head.msgh_size = sizeof(mig_reply_error_t);
        rep->Head.msgh_remote_port = hdr->msgh_local_port;
        rep->Head.msgh_local_port = MACH_PORT_NULL;
        rep->Head.msgh_voucher_port = MACH_PORT_NULL;
        rep->Head.msgh_id = hdr->msgh_id + 100;

        rep->NDR.mig_vers = 0;
        rep->NDR.if_vers = 0;
        rep->NDR.reserved1 = 0;
        rep->NDR.mig_encoding = 0;
        rep->NDR.int_rep = 1;
        rep->NDR.char_rep = 0;
        rep->NDR.float_rep = 0;
        rep->NDR.reserved2 = 0;

        rep->RetCode = -301; /* MIG_BAD_ID */

        if (g_ipc_trace) {
            bks_print_str("[bks] unknown msg id=");
            bks_print_uint(hdr->msgh_id);
            bks_print_str(" -> MIG_BAD_ID (-301)\n");
        }

        *out_reply_size = sizeof(mig_reply_error_t);
        return 1;
    }
}
