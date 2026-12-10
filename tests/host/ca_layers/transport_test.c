/* SPDX-License-Identifier: MIT */
#include "ca_layer_transport.h"
#include "ca_layer_scene.h"
#include "../../../gpu/metal-plugin/wire.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int64_t mono_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}
static void exact(int fd, void *p, size_t n) { assert(recv(fd, p, n, MSG_WAITALL) == (ssize_t)n); }
static void exchange_status(int fd, unsigned op, const void *expect, size_t size, uint32_t status,
                            const void *reply, size_t n) {
    IWHeader h;
    exact(fd, &h, sizeof(h));
    assert(h.op == op && h.version == (op < 9 ? 1u : 2u) && h.magic == (op < 9 ? IW_MAGIC : IW_MAGIC2));
    assert(h.size == size && !h.status && !h.flags && size <= 256);
    uint8_t b[256];
    if (size) {
        exact(fd, b, size);
        assert(!memcmp(b, expect, size));
    }
    h.size = n;
    h.status = status;
    /* Fragment the reply at the Linux stream boundary. */
    assert(write(fd, &h, 3) == 3);
    if (status) {
        uint8_t tail[sizeof(h) - 3 + 256];
        assert(n <= 256);
        memcpy(tail, (uint8_t *)&h + 3, sizeof(h) - 3);
        if (n)
            memcpy(tail + sizeof(h) - 3, reply, n);
        assert(write(fd, tail, sizeof(h) - 3 + n) == (long)(sizeof(h) - 3 + n));
    } else {
        assert(write(fd, (uint8_t *)&h + 3, sizeof(h) - 3) == (long)sizeof(h) - 3);
        if (n)
            assert(write(fd, reply, n) == (long)n);
    }
}
static void exchange(int fd, unsigned op, const void *expect, size_t size, const void *reply, size_t n) {
    exchange_status(fd, op, expect, size, 0, reply, n);
}

/* Require several complete requests before any reply, then split a reply
 * header. The last two sessions test a failed middle op and a truncated tail. */
static void release_window(int fd, unsigned first, unsigned count, int fail) {
    IWHeader replies[32];
    assert(count <= 32);
    for (unsigned i = 0; i < count; ++i) {
        uint32_t handle;
        exact(fd, &replies[i], sizeof(IWHeader));
        const IWHeader expected = {IW_MAGIC, 1, IW_RELEASE, 4, 0, 0};
        assert(!memcmp(&replies[i], &expected, sizeof(expected)));
        exact(fd, &handle, sizeof(handle));
        assert(handle == first + i);
        replies[i].size = 0;
    }
    if (fail == 1)
        replies[1].status = 1;
    size_t tail = count * sizeof(IWHeader) - 7 - (fail == 2);
    assert(write(fd, replies, 7) == 7);
    assert(write(fd, (uint8_t *)replies + 7, tail) == (ssize_t)tail);
}
/* The peer reads each entire manifest before returning any handles. */
static void batch_burst(int fd, uint32_t first, uint32_t count) {
    IWHeader hdr;
    exact(fd, &hdr, sizeof(hdr));
    const IWHeader expected = {IW_MAGIC2, 2, 23, 4 + 20 * count, 0, 0};
    assert(!memcmp(&hdr, &expected, sizeof(hdr)));
    uint32_t n;
    exact(fd, &n, sizeof(n));
    assert(n == count && n <= CA_LAYER_UPLOAD_BATCH_MAX);
    uint32_t ids[CA_LAYER_UPLOAD_BATCH_MAX];
    for (uint32_t i = 0; i < n; ++i) {
        uint32_t entry[5];
        exact(fd, entry, sizeof(entry));
        const uint32_t want[] = {80, 1, 1, 4, first + i};
        assert(!memcmp(entry, want, sizeof(want)));
        ids[i] = first + i + 1;
    }
    hdr.size = 4 * n;
    assert(write(fd, &hdr, sizeof(hdr)) == sizeof(hdr));
    assert(write(fd, ids, hdr.size) == (ssize_t)hdr.size);
}
int main(int argc, char **argv) {
    assert(argc == 2);
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    assert(strlen(argv[1]) < sizeof(addr.sun_path));
    strcpy(addr.sun_path, argv[1]);
    int server = socket(AF_UNIX, SOCK_STREAM, 0);
    assert(!bind(server, (struct sockaddr *)&addr, sizeof(addr)) && !listen(server, 1));
    struct {
        IWLayerScene header;
        IWLayerDraw draw[2];
    } packet = {
        .header = {2, 2, 2, IW_SCENE_SCANOUT, 7},
        .draw =
            {
                {.kind = IW_SCENE_VIBRANT_MASK,
                 .texture = 14,
                 .dst = {0, 0, 2, 2},
                 .clip = {0, 0, 2, 2},
                 .uv = {0, 0, 1, 1},
                 .rgba = {(float)IW_SCENE_MAX_MATRIX_HANDLE, 1.f, 0.f, 0.f},
                 .opacity = 1.f},
                {.kind = IW_SCENE_BACKDROP_MATERIAL,
                 .texture = 0,
                 .dst = {0, 0, 2, 2},
                 .clip = {0, 0, 2, 2},
                 .uv = {0, 0, 0, 0},
                 .rgba = {(float)IW_SCENE_MAX_MATERIAL_HANDLE, 0.f, 0.f, 0.f},
                 .opacity = 1.f,
                 .sigma = 67.5f},
            },
    };
    _Static_assert(sizeof(packet) == 220, "contiguous op20 kind5+kind6 packet");
    const uint32_t matrix_bits[20] = {
        0x3f99ba5eu, 0xbf1670b0u, 0xbde82060u, 0x00000000u, 0x3dcccccdU,
        0xbe98fbcau, 0x3f69bd51u, 0xbde9fb61u, 0x00000000u, 0x3dcccccdU,
        0xbe99728au, 0xbf1617a0u, 0x3fb16873u, 0x00000000u, 0x3dcccccdU,
        0x00000000u, 0x00000000u, 0x00000000u, 0x3f800000u, 0x00000000u,
    };
    float matrix[20];
    memcpy(matrix, matrix_bits, sizeof(matrix));
    const IWBackdropMaterial material = {
        .flags = IW_MAT_LUMA_CURVE | IW_MAT_SATURATE | IW_MAT_BRIGHTNESS,
        .luma_values = {0.80f, 0.90f, 1.10f, 0.825f},
        .luma_amount = 0.75f,
        .saturation = 1.1f,
        .brightness = 0.1f,
    };
    uint32_t handle_min = 1, handle_max = IW_SCENE_MAX_MATRIX_HANDLE;
    uint32_t handle_zero = 0, handle_overflow = IW_SCENE_MAX_MATRIX_HANDLE + 1;
    uint16_t short_reply = 1;
    uint32_t config[] = {2, 2, 80}, word = 14, caps = 5;
    uint32_t ca_config[] = {(1u << 31) | 2, 2, 80}, ca_detach[] = {1u << 31, 0, 80};
    uint32_t revoked = 2, submitted = 0;
    uint32_t texture[] = {80, 2, 2, 0x12345678, 0, 0x456ab, 0xff123456};
    const char feature[] = "identity upload-batch-v1 scene-half-turn-v1";
    const char timing_feature[] = "identity scanout-timing-v1";
    uint32_t ca_timed[] = {(1u << 31) | (1u << 30) | 2, 2, 80}, caps5 = 5;
    const uint32_t batch[] = {2, 80, 1, 1, 4, 101, 80, 1, 1, 4, 102};
    const uint32_t legacy1[] = {80, 1, 1, 101}, legacy2[] = {80, 1, 1, 102};
    uint32_t ids[] = {301, 302};
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) {
        int fd = accept(server, NULL, NULL);
        assert(fd >= 0);
        exchange(fd, 1, NULL, 0, "identity", 8);
        exchange(fd, 14, config, sizeof(config), &caps, 4);
        exchange(fd, 10, texture, sizeof(texture), &word, 4);
        exchange(fd, IW_VIBRANT_MATRIX, matrix, sizeof(matrix), &handle_min, 4);
        exchange(fd, IW_VIBRANT_MATRIX, matrix, sizeof(matrix), &handle_max, 4);
        exchange(fd, IW_BACKDROP_MATERIAL, &material, sizeof(material), &handle_min, 4);
        exchange(fd, IW_BACKDROP_MATERIAL, &material, sizeof(material), &handle_max, 4);
        exchange(fd, 20, &packet, sizeof(packet), NULL, 0);
        /* Switch to CA receipts. No new HELLO, op10, op21 or op22 between
         * revoke and resubmitting this exact scene with its original handles. */
        exchange(fd, 14, ca_config, sizeof(ca_config), &caps, 4);
        exchange(fd, 20, &packet, sizeof(packet), &revoked, 4);
        exchange(fd, 14, ca_detach, sizeof(ca_detach), &caps, 4);
        exchange(fd, 14, ca_config, sizeof(ca_config), &caps, 4);
        exchange(fd, 20, &packet, sizeof(packet), &submitted, 4);
        exchange(fd, 7, &word, 4, NULL, 0);
        exchange(fd, 16, NULL, 0, NULL, 0);
        char c;
        assert(!read(fd, &c, 1));
        close(fd);
        /* Session 2: copy-only scanout, out-of-range handles (0, 2^24+1), short reply, helper error. */
        fd = accept(server, NULL, NULL);
        assert(fd >= 0);
        exchange(fd, 1, NULL, 0, "identity", 8);
        caps = 1;
        exchange(fd, 14, config, sizeof(config), &caps, 4);
        exchange(fd, IW_VIBRANT_MATRIX, matrix, sizeof(matrix), &handle_zero, 4);
        exchange(fd, IW_VIBRANT_MATRIX, matrix, sizeof(matrix), &handle_overflow, 4);
        exchange(fd, IW_VIBRANT_MATRIX, matrix, sizeof(matrix), &short_reply, sizeof(short_reply));
        exchange(fd, IW_BACKDROP_MATERIAL, &material, sizeof(material), &handle_zero, 4);
        exchange(fd, IW_BACKDROP_MATERIAL, &material, sizeof(material), &handle_overflow, 4);
        exchange(fd, IW_BACKDROP_MATERIAL, &material, sizeof(material), &short_reply, sizeof(short_reply));
        exchange_status(fd, IW_VIBRANT_MATRIX, matrix, sizeof(matrix), 1, "limit", 5);
        assert(read(fd, &c, 1) <= 0);
        close(fd);
        /* Session 3: unexpected EOF during op21 reply. */
        fd = accept(server, NULL, NULL);
        assert(fd >= 0);
        exchange(fd, 1, NULL, 0, "identity", 8);
        IWHeader h;
        uint8_t body[80];
        exact(fd, &h, sizeof(h));
        assert(h.op == IW_VIBRANT_MATRIX && h.version == 2 && h.magic == IW_MAGIC2 && h.size == 80);
        exact(fd, body, sizeof(body));
        assert(!memcmp(body, matrix, sizeof(matrix)));
        close(fd);
        /* Session 4: helper op22 status error and unexpected EOF. */
        fd = accept(server, NULL, NULL);
        assert(fd >= 0);
        exchange(fd, 1, NULL, 0, "identity", 8);
        exchange_status(fd, IW_BACKDROP_MATERIAL, &material, sizeof(material), 1, "limit", 5);
        assert(read(fd, &c, 1) <= 0);
        close(fd);
        fd = accept(server, NULL, NULL);
        assert(fd >= 0);
        exchange(fd, 1, NULL, 0, "identity", 8);
        exact(fd, &h, sizeof(h));
        assert(h.op == IW_BACKDROP_MATERIAL && h.version == 2 && h.magic == IW_MAGIC2 && h.size == 32);
        exact(fd, body, sizeof(material));
        assert(!memcmp(body, &material, sizeof(material)));
        close(fd);
        for (int fail = 0; fail <= 2; ++fail) {
            fd = accept(server, NULL, NULL);
            assert(fd >= 0);
            exchange(fd, 1, NULL, 0, "identity", 8);
            release_window(fd, 100, fail ? 3 : 32, fail);
            if (!fail)
                release_window(fd, 132, 3, 0);
            if (fail != 2)
                assert(!read(fd, &c, 1));
            close(fd);
        }
        for (int legacy = 0; legacy <= 1; ++legacy) {
            for (int fail = 0; fail <= 1; ++fail) {
                fd = accept(server, NULL, NULL);
                assert(fd >= 0);
                exchange(fd, 1, NULL, 0, legacy ? "legacy" : feature, legacy ? 6 : sizeof(feature) - 1);
                if (legacy) {
                    exchange(fd, 10, legacy1, sizeof(legacy1), ids, 4);
                    exchange_status(fd, 10, legacy2, sizeof(legacy2), fail, fail ? (void *)"limit" : ids + 1, fail ? 5 : 4);
                } else {
                    exchange_status(fd, 23, batch, sizeof(batch), fail, fail ? (void *)"limit" : ids, fail ? 5 : 8);
                }
                /* A failed legacy transfer closes the session owning the first handle. */
                assert(!read(fd, &c, 1));
                close(fd);
            }
        }
        for (int bad = 0; bad < 3; ++bad) {
            fd = accept(server, NULL, NULL);
            assert(fd >= 0);
            exchange(fd, 1, NULL, 0, feature, sizeof(feature) - 1);
            const uint32_t invalid[] = {71, bad == 1 ? 71 : 0};
            exchange(fd, 23, batch, sizeof(batch), invalid, bad == 2 ? 4 : sizeof(invalid));
            assert(!read(fd, &c, 1));
            close(fd);
        }
        fd = accept(server, NULL, NULL);
        assert(fd >= 0);
        exchange(fd, 1, NULL, 0, feature, sizeof(feature) - 1);
        batch_burst(fd, 0, 64);
        batch_burst(fd, 64, 36);
        assert(!read(fd, &c, 1));
        close(fd);
        /* scanout-timing-v1: the timing bit rides only on a real CA attach;
         * op20 then answers disposition, held | credits << 16, latch, cadence. */
        fd = accept(server, NULL, NULL);
        assert(fd >= 0);
        exchange(fd, 1, NULL, 0, timing_feature, sizeof(timing_feature) - 1);
        exchange(fd, 14, ca_timed, sizeof(ca_timed), &caps5, 4);
        struct { uint32_t disposition, held; int64_t latch, period; } tr = {0, 2 | 2u << 16, mono_ns() - 2000000, 8333333};
        exchange(fd, 20, &packet, sizeof(packet), &tr, sizeof(tr));
        tr.held = 1 | 2u << 16;
        exchange(fd, 20, &packet, sizeof(packet), &tr, sizeof(tr));
        tr.held = 2 | 2u << 16;
        tr.period = 39908000; /* YouTube 092.4a: 60 Hz producer missing refreshes */
        exchange(fd, 20, &packet, sizeof(packet), &tr, sizeof(tr));
        exchange(fd, 14, ca_detach, sizeof(ca_detach), &caps5, 4);
        exchange(fd, 20, &packet, sizeof(packet), &revoked, 4);
        exchange(fd, 16, NULL, 0, NULL, 0);
        assert(!read(fd, &c, 1));
        close(fd);
        close(server);
        _exit(0);
    }
    close(server);
    uint32_t got;
    assert(ca_layer_connect(argv[1]) == CA_LAYER_CONNECTED && ca_layer_configure_scanout(2, 2));
    /* NULL out-handle or NULL handles with count > 0 must be rejected locally. */
    assert(!ca_layer_upload(2, 2, texture + 3, NULL));
    assert(ca_layer_release_many(NULL, 0));
    assert(!ca_layer_release_many(NULL, 1));
    assert(!ca_layer_release_many(NULL, 5));
    assert(ca_layer_upload(2, 2, texture + 3, &got) && got == word);
    /* Nonfinite or NULL matrices must be rejected locally without sending bytes. */
    uint32_t id = 99;
    assert(!ca_layer_register_matrix(NULL, &id) && !id);
    assert(!ca_layer_register_matrix(matrix, NULL));
    float bad[20];
    memcpy(bad, matrix, sizeof(bad));
    bad[4] = NAN;
    id = 77;
    assert(!ca_layer_register_matrix(bad, &id) && !id);
    bad[4] = INFINITY;
    id = 77;
    assert(!ca_layer_register_matrix(bad, &id) && !id);
    bad[4] = -INFINITY;
    id = 77;
    assert(!ca_layer_register_matrix(bad, &id) && !id);
    assert(ca_layer_register_matrix(matrix, &id) && id == handle_min);
    assert(ca_layer_register_matrix(matrix, &id) && id == handle_max);
    /* Malformed op22 materials must be rejected locally without sending bytes. */
    id = 99;
    assert(!ca_layer_register_material(NULL, &id) && !id);
    assert(!ca_layer_register_material(&material, NULL));
    const IWBackdropMaterial bad_mats[] = {
        {.flags = 0, .saturation = 1.f},
        {.flags = 8, .saturation = 1.f},
        {.flags = IW_MAT_LUMA_CURVE, .luma_values = {4.1f, 0, 0, 0}, .luma_amount = 1.f, .saturation = 1.f},
        {.flags = IW_MAT_LUMA_CURVE, .luma_values = {-4.1f, 0, 0, 0}, .luma_amount = 1.f, .saturation = 1.f},
        {.flags = IW_MAT_LUMA_CURVE, .luma_values = {NAN, 0, 0, 0}, .luma_amount = 1.f, .saturation = 1.f},
        {.flags = IW_MAT_LUMA_CURVE, .luma_values = {0, 0, 0, 0}, .luma_amount = 1.1f, .saturation = 1.f},
        {.flags = IW_MAT_SATURATE, .luma_values = {0.5f, 0, 0, 0}, .saturation = 1.2f}, /* non-canonical luma */
        {.flags = IW_MAT_SATURATE, .saturation = 4.1f},
        {.flags = IW_MAT_BRIGHTNESS, .saturation = 1.2f, .brightness = 0.1f}, /* non-canonical saturation */
        {.flags = IW_MAT_BRIGHTNESS, .saturation = 1.f, .brightness = -1.1f},
        {.flags = IW_MAT_LUMA_CURVE, .luma_values = {0, 0, 0, 0}, .luma_amount = 0.5f, .saturation = 1.f, .brightness = 0.1f},
    };
    for (size_t i = 0; i < sizeof(bad_mats) / sizeof(bad_mats[0]); ++i) {
        id = 77;
        assert(!ca_layer_register_material(&bad_mats[i], &id) && !id);
    }
    assert(ca_layer_register_material(&material, &id) && id == handle_min);
    assert(ca_layer_register_material(&material, &id) && id == handle_max);
    assert(ca_layer_submit(&packet, sizeof(packet), NULL, 0));
    uint32_t disposition = UINT32_MAX;
    assert(ca_layer_configure_scanout(ca_config[0], ca_config[1]));
    assert(ca_layer_submit(&packet, sizeof(packet), &disposition, 4) && disposition == revoked);
    assert(ca_layer_configure_scanout(ca_detach[0], ca_detach[1]));
    assert(ca_layer_configure_scanout(ca_config[0], ca_config[1]));
    assert(ca_layer_submit(&packet, sizeof(packet), &disposition, 4) && disposition == submitted);
    assert(ca_layer_release(got));
    ca_layer_disconnect();
    /* Session 2: copy-only scanout, out-of-range handles, short reply, helper op21 error. */
    assert(ca_layer_connect(argv[1]) && !ca_layer_configure_scanout(2, 2));
    for (int k = 0; k < 3; ++k) {
        id = 55;
        assert(!ca_layer_register_matrix(matrix, &id) && !id);
    }
    for (int k = 0; k < 3; ++k) {
        id = 55;
        assert(!ca_layer_register_material(&material, &id) && !id);
    }
    id = 55;
    assert(!ca_layer_register_matrix(matrix, &id) && !id);
    ca_layer_disconnect();
    /* Session 3: helper EOF during op21. */
    assert(ca_layer_connect(argv[1]));
    id = 55;
    assert(!ca_layer_register_matrix(matrix, &id) && !id);
    ca_layer_disconnect();
    /* Session 4: helper op22 status error and EOF. */
    assert(ca_layer_connect(argv[1]));
    id = 55;
    assert(!ca_layer_register_material(&material, &id) && !id);
    ca_layer_disconnect();
    assert(ca_layer_connect(argv[1]));
    id = 55;
    assert(!ca_layer_register_material(&material, &id) && !id);
    ca_layer_disconnect();
    uint32_t releases[35];
    for (unsigned i = 0; i < 35; ++i)
        releases[i] = 100 + i;
    for (int fail = 0; fail <= 2; ++fail) {
        assert(ca_layer_connect(argv[1]));
        assert(ca_layer_release_many(NULL, 0));
        assert(ca_layer_release_many(releases, fail ? 3 : 35) == !fail);
        ca_layer_disconnect();
    }
    const ca_layer_upload_entry entries[] = {{1, 1, legacy1 + 3}, {1, 1, legacy2 + 3}};
    for (int legacy = 0; legacy <= 1; ++legacy) {
        for (int fail = 0; fail <= 1; ++fail) {
            assert(ca_layer_connect(argv[1]));
            uint32_t out[] = {777, 888};
            assert(!ca_layer_upload_batch(entries, 65, out));
            const ca_layer_upload_entry too_large = {4096, 4096, legacy1};
            assert(!ca_layer_upload_batch(&too_large, 1, out));
            assert(ca_layer_upload_batch(entries, 2, out) == !fail);
            assert(out[0] == (fail ? 0 : ids[0]) && out[1] == (fail ? 0 : ids[1]));
            ca_layer_disconnect();
        }
    }
    for (int bad = 0; bad < 3; ++bad) {
        uint32_t out[] = {17, 18};
        assert(ca_layer_connect(argv[1]) == (CA_LAYER_CONNECTED | CA_LAYER_TURNED_UV));
        assert(!ca_layer_upload_batch(entries, 2, out) && !out[0] && !out[1]);
        ca_layer_disconnect();
    }
    assert(ca_layer_connect(argv[1]));
    uint32_t pixels[100], handles[100];
    ca_layer_upload_entry burst[100];
    for (unsigned i = 0; i < 100; ++i) {
        pixels[i] = i;
        burst[i] = (ca_layer_upload_entry){1, 1, pixels + i};
    }
    assert(ca_layer_upload_batch(burst, 64, handles));
    assert(ca_layer_upload_batch(burst + 64, 36, handles + 64));
    for (unsigned i = 0; i < 100; ++i)
        assert(handles[i] == i + 1);
    ca_layer_disconnect();
    ca_presenter_timing t;
    assert(!ca_layer_presenter_timing(&t) && !ca_layer_presenter_busy(mono_ns()));
    assert(ca_layer_connect(argv[1]));
    assert(ca_layer_configure_scanout(ca_config[0], ca_config[1]));
    disposition = UINT32_MAX;
    assert(ca_layer_submit(&packet, sizeof(packet), &disposition, 4) && disposition == submitted);
    assert(ca_layer_presenter_timing(&t) && t.held == 2 && t.credits == 2 && t.period_ns == 8333333);
    assert(t.latch_ns > 0 && t.latch_ns < t.reply_ns && t.reply_ns <= mono_ns());
    /* A pump waking on the predicted latch can start collecting its next
     * frame. A grace period past the latch throws that whole slot away. */
    int64_t next_latch = t.latch_ns + ((t.reply_ns - t.latch_ns) / t.period_ns + 1) * t.period_ns;
    assert(ca_layer_presenter_busy(t.reply_ns) && ca_layer_presenter_busy(next_latch - 1));
    assert(!ca_layer_presenter_busy(next_latch) && !ca_layer_presenter_busy(next_latch + 200000));
    assert(ca_layer_submit(&packet, sizeof(packet), &disposition, 4) && disposition == submitted);
    assert(ca_layer_presenter_timing(&t) && t.held == 1 && !ca_layer_presenter_busy(t.reply_ns));
    assert(ca_layer_submit(&packet, sizeof(packet), &disposition, 4) && disposition == submitted);
    assert(ca_layer_presenter_timing(&t) && t.latch_ns > 0 && !t.period_ns && t.held == 2);
    assert(ca_layer_presenter_busy(t.reply_ns) && !ca_layer_presenter_busy(t.reply_ns + CA_CAPTURE_INTERVAL_NS));
    /* Detaching drops the timing reply; a plain 4-byte disposition follows. */
    assert(ca_layer_configure_scanout(ca_detach[0], ca_detach[1]));
    assert(ca_layer_submit(&packet, sizeof(packet), &disposition, 4) && disposition == revoked);
    ca_layer_disconnect();
    int status;
    assert(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && !WEXITSTATUS(status));
    unlink(argv[1]);
    puts("transport: HELLO/configure/upload/vibrant-matrix/backdrop-material/kind5+6-scene/release/drain, 100 textures in 2 batches, legacy fallback, presenter timing, errors and bounds passed");
}
