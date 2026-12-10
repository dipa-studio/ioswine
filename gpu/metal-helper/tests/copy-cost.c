/* Time the existing IWM1 STORE/readback path, not display frames or isolated GPU time. */
#include "../../metal-plugin/wire.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static uint64_t now_ns(void) {
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t) != 0) abort();
    return (uint64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

static int measure(IWClient *client, unsigned width, unsigned height) {
    size_t row = (size_t)width * 4;
    IWImage image = {NULL, row * height, row, width, height};
    image.bytes = calloc(1, image.length);
    if (!image.bytes) return 1;
    IWBytes draws = {0};
    IWPass pass = {width, height, 2, 1, {0, 1, 1, 1}};
    int rc = 0;
    /* Alternate colors so a stale reply cannot pass. Keep warm-up (0..2)
     * in the raw output but out of the reported steady-state distribution. */
    for (unsigned i = 0; i < 35; ++i) {
        pass.clear[0] = i & 1;
        pass.clear[1] = 1 - (i & 1);
        const uint8_t expected[] = {255, (uint8_t)(pass.clear[1] * 255), (uint8_t)(pass.clear[0] * 255), 255};
        uint64_t start = now_ns();
        bool ok = iw_render(client, image, pass, &draws);
        uint64_t end = now_ns();
        if (!ok || memcmp(image.bytes, expected, 4) || memcmp(image.bytes + image.length - 4, expected, 4)) {
            fprintf(stderr, "%ux%u frame %u: %s\n", width, height, i, ok ? "unexpected pixels" : client->error);
            rc = 1;
            break;
        }
        printf("%u,%u,%u,%" PRIu64 "\n", width, height, i, end - start);
    }
    free(image.bytes);
    return rc;
}

int main(int argc, char **argv) {
    if (argc != 2) { fputs("usage: copy-cost HELPER_SOCKET\n", stderr); return 2; }
    IWClient client;
    IWBytes identity = {0};
    if (!iw_connect(&client, argv[1]) || !iw_rpc(&client, IW_HELLO, NULL, 0, &identity)) {
        fprintf(stderr, "%s\n", client.error);
        iw_close(&client);
        iw_free(&identity);
        return 1;
    }
    fprintf(stderr, "IWM1 copy-path device: %.*s\n", (int)identity.size, (char *)identity.data);
    iw_free(&identity);
    puts("width,height,frame,roundtrip_ns");
    int rc = measure(&client, 1080, 2400);
    if (!rc) rc = measure(&client, 1440, 3200);
    iw_close(&client);
    return rc;
}
