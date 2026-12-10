/* Host controls: enter through the service's registration and handler.
 * Only registration is mocked. Requests and replies use real xpcwire. */
#include "svchost.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

int aq_receipt_init(void);
static const char *mode;
static svchost_handler_t handler;

const char *lsk_getenv(const char *name) {
    assert(strcmp(name, "IOSWINE_AQ_RECEIPT") == 0);
    return mode;
}

int svchost_init(void) { return KERN_SUCCESS; }

mach_port_name_t svchost_lookup_port(const char *name) {
    assert(strcmp(name, "com.apple.audio.AudioQueueServer") == 0);
    return handler ? 0x703 : MACH_PORT_NULL;
}

int svchost_register(const char *name, svchost_handler_t callback, void *ctx, mach_port_name_t *port) {
    assert(strcmp(name, "com.apple.audio.AudioQueueServer") == 0);
    assert(callback && !handler && !ctx && !port);
    handler = callback;
    return KERN_SUCCESS;
}

enum variation {
    PCM_48000, PCM_44100, QUERY_SERVER, UNSIGNED_ID, INPUT_QUEUE,
    NO_SESSION, LARGE_SESSION, WRONG_FLAGS_TYPE, SHORT_ASBD, MONO, SHORT_REPLY
};

static void exercise(enum variation variation, int expected_handler, int expected_status) {
    /* Little-endian arm64 ABI, independent of the guest fixture initializer. */
    uint8_t asbd[] = {
        0, 0, 0, 0, 0, 0x70, 0xe7, 0x40, 'm', 'c', 'p', 'l', 12, 0, 0, 0,
        4, 0, 0, 0, 1, 0, 0, 0, 4, 0, 0, 0, 2, 0, 0, 0, 16, 0, 0, 0, 0, 0, 0, 0
    };
    if (variation == PCM_44100) {
        const uint8_t rate[] = {0, 0, 0, 0, 0x80, 0x88, 0xe5, 0x40};
        memcpy(asbd, rate, sizeof(rate));
    }
    if (variation == MONO) asbd[28] = 1;

    uint8_t body[256], response[128];
    xw_builder req, reply;
    assert(xw_builder_init(&req, body, sizeof(body)) == XW_OK);
    assert(xw_dict_begin(&req) == XW_OK);
    if (variation == UNSIGNED_ID)
        assert(xw_dict_add_uint64(&req, "#", 129277188) == XW_OK);
    else
        assert(xw_dict_add_int64(&req, "#", variation == QUERY_SERVER ? 129277187 : 129277188) == XW_OK);
    assert(xw_dict_add_bool(&req, "isInput", variation == INPUT_QUEUE) == XW_OK);
    if (variation == WRONG_FLAGS_TYPE)
        assert(xw_dict_add_int64(&req, "flags", 0) == XW_OK);
    else
        assert(xw_dict_add_uint64(&req, "flags", 0) == XW_OK);
    if (variation != NO_SESSION)
        assert(xw_dict_add_uint64(&req, "sessionID", variation == LARGE_SESSION ? UINT64_C(1) << 32 : 79) == XW_OK);
    assert(xw_dict_add_data(&req, "asbd", asbd, variation == SHORT_ASBD ? 39 : sizeof(asbd)) == XW_OK);
    assert(xw_dict_end(&req) == XW_OK);

    xw_reader rd;
    assert(xw_reader_init(&rd, body, xw_builder_len(&req), NULL, 0) == XW_OK);
    assert(xw_builder_init(&reply, response, variation == SHORT_REPLY ? 40 : sizeof(response)) == XW_OK);
    assert(handler(&rd, &reply, NULL) == expected_handler);
    if (expected_handler != 0) return; /* svchost discards a failed builder */

    assert(xw_reader_init(&rd, response, xw_builder_len(&reply), NULL, 0) == XW_OK);
    xw_value value;
    assert(xw_dict_find(&rd, "#", &value) == XW_OK && value.type == XW_TYPE_INT64 && value.i64 == -129277188);
    assert(xw_dict_find(&rd, ".error", &value) == XW_OK && value.type == XW_TYPE_INT64 && value.i64 == expected_status);
    assert(xw_dict_find(&rd, "queue", &value) == XW_ERR_NOT_FOUND);
    assert(xw_dict_find(&rd, "error", &value) == XW_ERR_NOT_FOUND);
}

int main(void) {
    assert(aq_receipt_init() == 0 && !handler);
    mode = "10";
    assert(aq_receipt_init() == 0 && !handler);
    mode = "1";
    assert(aq_receipt_init() == 0 && handler);
    assert(aq_receipt_init() == KERN_NAME_EXISTS);

    exercise(PCM_48000, 0, -80480);
    exercise(PCM_44100, 0, -80441);
    exercise(QUERY_SERVER, SVCHOST_ERR_UNKNOWN_MESSAGE, 0);
    exercise(UNSIGNED_ID, SVCHOST_ERR_UNKNOWN_MESSAGE, 0);
    exercise(INPUT_QUEUE, 0, -50);
    exercise(NO_SESSION, 0, -50);
    exercise(LARGE_SESSION, 0, -50);
    exercise(WRONG_FLAGS_TYPE, 0, -50);
    exercise(SHORT_ASBD, 0, -50);
    exercise(MONO, 0, -50);
    exercise(SHORT_REPLY, SVCHOST_ERR_NO_MEMORY, 0);
    puts("AQReceipt host: registration and 11 synthetic request/reply controls passed");
    return 0;
}
