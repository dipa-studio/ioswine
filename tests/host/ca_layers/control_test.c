/* The actual capture tick must establish a v1 control session even when a
 * later framework dependency fails. Run two canvas sizes; observe untouched
 * memfd pages, geometry, touch and visibility replay without a CPU PRESENT. */
#define main existing_present_suite
#include "../present_test.c"
#undef main
#include "ca_layer_capture.h"
#include <assert.h>

static int listener;
static unsigned width, height;
static uint64_t revision;

const char *lsk_getenv(const char *name) {
    return !strcmp(name, "FEATUREFLAGS_DISABLED") ? "SwiftUI/Solarium" : NULL;
}
static void *no_framework(const char *name) {
    (void)name;
    return NULL;
}
static void *control(void *unused) {
    (void)unused;
    int fd = accept(listener, NULL, NULL), mfd = -1, extra = -1;
    uint16_t type;
    uint32_t len;
    uint8_t b[128];
    assert(fd >= 0 && !fake_read_header(fd, &type, &len, &mfd));
    assert(type == ISWS_MSG_HELLO && len == ISWS_HELLO_PAYLOAD_SIZE && mfd >= 0 &&
           !fake_recv_exact(fd, b, len));
    isws_hello_t hello;
    struct stat st;
    assert(!isws_decode_hello(b, len, &hello) && hello.width == width && hello.height == height);
    assert(!fstat(mfd, &st) && !st.st_blocks); /* fresh sparse memfd, no clear/draw */
    isws_ready_t ready = {.version = ISWS_VERSION, .flags = ISWS_READY_FLAG_VISIBILITY, .max_in_flight = 2};
    assert(!fake_send_msg(fd, ISWS_MSG_READY, b, isws_encode_ready(b, sizeof(b), &ready)));
    assert(!fake_read_header(fd, &type, &len, &extra) && extra == -1 &&
           type == ISWS_MSG_SUBSCRIBE_VISIBILITY && !len);
    isws_visibility_t v = {.epoch = 17, .revision = revision, .state = ISWS_VISIBILITY_STARTED};
    assert(!fake_send_msg(fd, ISWS_MSG_VISIBILITY, b, isws_encode_visibility(b, sizeof(b), &v)));
    isws_info_t info = {
        .client_w = width, .client_h = height, .screen_w = width, .screen_h = height, .scale = 1};
    assert(!fake_send_msg(fd, ISWS_MSG_INFO, b, isws_encode_info(b, sizeof(b), &info)));
    /* A reveal republishes the same dimensions for a fresh scanout target. */
    assert(!fake_send_msg(fd, ISWS_MSG_INFO, b, isws_encode_info(b, sizeof(b), &info)));
    assert(!fake_send_touch(fd, ISWS_TOUCH_DOWN, 0, 12, 13));
    /* No other client messages, especially no PRESENT. */
    assert(!fake_read_header(fd, &type, &len, &extra) && extra == -1 && type == ISWS_MSG_GOODBYE && !len);
    assert(!fstat(mfd, &st) && !st.st_blocks);
    close(mfd);
    close(fd);
    return NULL;
}

int main(void) {
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    snprintf(addr.sun_path + 1, sizeof(addr.sun_path) - 1, "ioswine-layer-ctl-%d", getpid());
    present_test_set_socket_name(addr.sun_path + 1);
    listener = socket(AF_UNIX, SOCK_STREAM, 0);
    size_t len = offsetof(struct sockaddr_un, sun_path) + 1 + strlen(addr.sun_path + 1);
    assert(!bind(listener, (struct sockaddr *)&addr, len) && !listen(listener, 2));
    void *roots[] = {&addr};
    for (revision = 1; revision <= 2; ++revision) {
        uint64_t before = present_info_revision();
        width = 180 + (unsigned)revision * 20;
        height = 220 + (unsigned)revision * 25;
        pthread_t thread;
        assert(!pthread_create(&thread, NULL, control, NULL));
        assert(!ca_layer_capture(no_framework, roots, 1, width, height, 1));
        assert(present_connected());
        present_event_t e[3];
        assert(drain_events(e, 3, 1000) == 3 && e[0].kind == PRESENT_EV_INFO &&
               e[1].kind == PRESENT_EV_INFO && e[2].kind == PRESENT_EV_TOUCH);
        assert(present_info_revision() == before + 2);
        assert(present_last_info().client_w == width && present_last_info().client_h == height);
        isws_visibility_t v;
        assert(present_get_visibility(&v) && v.epoch == 17 && v.revision == revision &&
               v.state == ISWS_VISIBILITY_STARTED);
        ca_layer_capture_shutdown();
        assert(!present_connected() && !pthread_join(thread, NULL));
    }
    close(listener);
    puts("control: two real v1 sessions, touch/INFO/visibility, zero memfd pages and zero CPU PRESENTs "
         "passed");
}
