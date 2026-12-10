/* Private svchost handler. Uses the existing w00t connection routing and
 * builds only the SWIX error branch. No queue state, callbacks or helper. */
#include "fixture.h"
#include "svchost.h"
#include <linux.h>

#define NEW_QUEUE_ID 0x07b49d04
#define SERVICE "com.apple.audio.AudioQueueServer"
#define LOG(s) ((void)sys_write(2, "[aq-receipt] " s "\n", sizeof("[aq-receipt] " s "\n") - 1))

static int fixture_status(xw_reader *request) {
    xw_value value;
    if (xw_dict_find(request, "isInput", &value) != XW_OK ||
        value.type != XW_TYPE_BOOL || value.boolean ||
        xw_dict_find(request, "flags", &value) != XW_OK ||
        value.type != XW_TYPE_UINT64 || value.u64 != 0 ||
        xw_dict_find(request, "sessionID", &value) != XW_OK ||
        value.type != XW_TYPE_UINT64 || value.u64 > UINT32_MAX ||
        xw_dict_find(request, "asbd", &value) != XW_OK || value.type != XW_TYPE_DATA ||
        !value.ptr || value.len != sizeof(AudioStreamBasicDescription)) return -50;

    /* XPC values have only four-byte alignment. Compare the 40 bytes in
     * place; do not cast the payload to a double-aligned ASBD. */
    AudioStreamBasicDescription expected = fixture_format(48000);
    if (__builtin_memcmp(value.ptr, &expected, sizeof(expected)) == 0) return RECEIPT_48000;
    expected.mSampleRate = 44100;
    if (__builtin_memcmp(value.ptr, &expected, sizeof(expected)) == 0) return RECEIPT_44100;
    return -50;
}

static int new_queue(xw_reader *request, xw_builder *reply, void *ctx) {
    (void)ctx;
    xw_value id;
    if (xw_dict_find(request, "#", &id) != XW_OK || id.type != XW_TYPE_INT64 ||
        id.i64 != NEW_QUEUE_ID) {
        LOG("unrecognized SWIX request");
        return SVCHOST_ERR_UNKNOWN_MESSAGE;
    }
    int status = fixture_status(request);
    if (xw_dict_begin(reply) != XW_OK ||
        xw_dict_add_int64(reply, "#", -NEW_QUEUE_ID) != XW_OK ||
        xw_dict_add_int64(reply, ".error", status) != XW_OK ||
        xw_dict_end(reply) != XW_OK) return SVCHOST_ERR_NO_MEMORY;

    switch (status) {
    case RECEIPT_48000: LOG("NewQueue stereo s16 48000; replying -80480"); break;
    case RECEIPT_44100: LOG("NewQueue stereo s16 44100; replying -80441"); break;
    default: LOG("NewQueue fields differ from fixture; replying -50"); break;
    }
    return 0; /* builder contains a nonzero OSStatus, no queue ID */
}

/* Only the private copy of daemons.o calls this in place of svchost_init. */
int aq_receipt_init(void) {
    int rc = svchost_init();
    if (rc != KERN_SUCCESS) return rc;
    const char *enable = lsk_getenv("IOSWINE_AQ_RECEIPT");
    if (!enable || enable[0] != '1' || enable[1] != '\0') return 0;
    if (svchost_lookup_port(SERVICE) != MACH_PORT_NULL) {
        LOG("not registered: service already present");
        return KERN_NAME_EXISTS;
    }
    rc = service_register(SERVICE, new_queue);
    if (rc == KERN_SUCCESS) LOG("registered NewQueue diagnostic");
    else LOG("service registration failed");
    return rc;
}
