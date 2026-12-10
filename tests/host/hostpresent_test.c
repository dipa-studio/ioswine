/*
 * hostpresent_test.c - Host unit test for tools/hostpresent/hostpresent.c.
 *
 * Uses the real present.c client in PRESENT_TEST mode against the real
 * hostpresent server + control FIFO (compiled with -DHOSTPRESENT_LIB).
 * Covers:
 *   - HELLO -> READY + INFO (1440x3200 logical window)
 *   - FRAME -> FRAME_DONE (buffer 0 full frame + buffer 1 damage)
 *   - ctl FIFO `shot` -> RGBA pixels and their session/PRESENT ID, including reconnect
 *   - ctl FIFO `tap X Y` -> TOUCH DOWN + UP in client pixel coordinates
 *   - ctl FIFO `swipe X1 Y1 X2 Y2 MS` -> TOUCH DOWN + MOVEs + UP
 *   - opt-in FIFO `text` commands -> existing TEXT payloads on the same connection
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "hostpresent.h"
#include "present.h"
#include "protocol.h"

extern void present_test_set_socket_name(const char *name);

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        g_failures++; \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

static int64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

static void sleep_ms(int ms) {
    struct timespec ts = { .tv_sec = ms / 1000,
                           .tv_nsec = (ms % 1000) * 1000000L };
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) { }
}

static uint32_t rd_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static uint16_t rd_le16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static int write_ctl_bytes(const char *ctl_path, const char *cmd, size_t len) {
    int fd = open(ctl_path, O_WRONLY);
    if (fd < 0) return -1;
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, cmd + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            close(fd);
            return -1;
        }
        off += (size_t)n;
    }
    close(fd);
    return 0;
}

static int write_ctl(const char *ctl_path, const char *cmd) {
    return write_ctl_bytes(ctl_path, cmd, strlen(cmd));
}

static int collect_events(present_event_t *out, int max_ev, int want_kind,
                          int min_count, int timeout_ms) {
    int count = 0;
    int64_t deadline = now_ms() + timeout_ms;
    while (count < max_ev) {
        present_event_t ev;
        while (count < max_ev && present_poll_event(&ev) == 1) {
            if (want_kind < 0 || (int)ev.kind == want_kind) {
                out[count++] = ev;
            }
        }
        if (count >= min_count) break;
        int64_t rem = deadline - now_ms();
        if (rem <= 0) break;
        int wait_slice = rem > 50 ? 50 : (int)rem;
        int wr = present_wait_readable(wait_slice);
        if (wr < 0) break;
        if (present_pump() != 0) break;
    }
    return count;
}

static void verify_png_file(const char *path, uint32_t exp_w, uint32_t exp_h,
                            const char *exp_present, uint8_t exp_red) {
    FILE *fp = fopen(path, "rb");
    CHECK(fp != NULL);
    if (!fp) return;

    fseek(fp, 0, SEEK_END);
    long fsz = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    CHECK(fsz > 64);
    if (fsz <= 64) {
        fclose(fp);
        return;
    }

    uint8_t *buf = (uint8_t *)malloc((size_t)fsz);
    CHECK(buf != NULL);
    if (!buf) {
        fclose(fp);
        return;
    }
    size_t got = fread(buf, 1, (size_t)fsz, fp);
    fclose(fp);
    CHECK(got == (size_t)fsz);

    static const uint8_t sig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    CHECK(memcmp(buf, sig, 8) == 0);

    size_t pos = 8;
    int saw_ihdr = 0, saw_idat = 0, saw_iend = 0;
    int present_tags = 0;
    uint8_t *idat_data = NULL;
    size_t idat_len = 0;

    while (pos + 12 <= got) {
        uint32_t clen = rd_be32(buf + pos);
        const char *ctype = (const char *)(buf + pos + 4);
        CHECK(pos + 12 + (size_t)clen <= got);
        if (pos + 12 + (size_t)clen > got) break;
        const uint8_t *cdata = buf + pos + 8;

        if (memcmp(ctype, "IHDR", 4) == 0) {
            saw_ihdr = 1;
            CHECK(clen == 13);
            if (clen == 13) {
                CHECK(rd_be32(cdata + 0) == exp_w);
                CHECK(rd_be32(cdata + 4) == exp_h);
                CHECK(cdata[8] == 8);
                CHECK(cdata[9] == 6);
            }
        } else if (memcmp(ctype, "tEXt", 4) == 0 && clen >= sizeof("ioswine.present") &&
                   memcmp(cdata, "ioswine.present", sizeof("ioswine.present")) == 0) {
            size_t value_len = clen - sizeof("ioswine.present");
            CHECK(value_len == strlen(exp_present) &&
                  memcmp(cdata + sizeof("ioswine.present"), exp_present, value_len) == 0);
            present_tags++;
        } else if (memcmp(ctype, "IDAT", 4) == 0) {
            saw_idat = 1;
            if (!idat_data) {
                idat_data = (uint8_t *)malloc(clen);
                if (idat_data) {
                    memcpy(idat_data, cdata, clen);
                    idat_len = clen;
                }
            }
        } else if (memcmp(ctype, "IEND", 4) == 0) {
            saw_iend = 1;
            CHECK(clen == 0);
        }
        pos += 12 + (size_t)clen;
    }
    CHECK(saw_ihdr);
    CHECK(present_tags == 1);
    CHECK(saw_idat);
    CHECK(saw_iend);
    CHECK(pos == got);

    /* Unpack stored DEFLATE stream from IDAT and check first two pixels. */
    CHECK(idat_data && idat_len >= 16);
    if (idat_data && idat_len >= 16) {
        CHECK(idat_data[0] == 0x78 && idat_data[1] == 0x01);
        /* First stored block header at offset 2..6. */
        uint16_t blen = rd_le16(idat_data + 3);
        uint16_t nlen = rd_le16(idat_data + 5);
        CHECK((uint16_t)(~blen) == nlen);
        CHECK(blen >= 9);
        /* Scanline 0 starts at idat_data + 7: filter=0, then RGBA pixels. */
        const uint8_t *row0 = idat_data + 7;
        CHECK(row0[0] == 0); /* filter byte 0 */
        CHECK(row0[1] == exp_red && row0[2] == 0x22 &&
              row0[3] == 0x33 && row0[4] == 0xFF);
        /* Pixel (1,0) from BGRA 0x00000000 -> opaque white (0xFF,0xFF,0xFF,0xFF). */
        CHECK(row0[5] == 0xFF && row0[6] == 0xFF &&
              row0[7] == 0xFF && row0[8] == 0xFF);
    }

    free(idat_data);
    free(buf);
}

/* The control thread processes lines in order. Receiving the tap proves the
 * preceding shot finished, even when no frame was available to publish. */
static void shot_then_tap(const char *ctl, const char *path) {
    char commands[512];
    snprintf(commands, sizeof(commands), "shot %s\ntap 720 1600\n", path);
    CHECK(write_ctl(ctl, commands) == 0);
    present_event_t events[2];
    CHECK(collect_events(events, 2, PRESENT_EV_TOUCH, 2, 5000) == 2);
}

static void test_text_commands(const char *ctl) {
    present_event_t ev[6];
    const char marked[] = "e\xcc\x81\xf0\x9f\x98\x80";
    /* Split a hex pair across writes. Inspect borrowed bytes before the next pump. */
    CHECK(write_ctl(ctl, "text marked 65c") == 0);
    CHECK(write_ctl(ctl, "C81f09F9880\n") == 0);
    int count = collect_events(ev, 1, -1, 1, 2000);
    CHECK(count == 1 && ev[0].kind == PRESENT_EV_TEXT);
    if (count == 1 && ev[0].kind == PRESENT_EV_TEXT) {
        const isws_text_t *t = &ev[0].u.text;
        CHECK(t->kind == ISWS_TEXT_MARKED && t->count == sizeof(marked) - 1);
        CHECK(t->utf8_len == sizeof(marked) - 1 && memcmp(t->utf8, marked, t->utf8_len) == 0);
    }

    char boundary[sizeof("text commit ") + 2 * 257 + 1];
    const size_t prefix = sizeof("text commit ") - 1;
    memcpy(boundary, "text commit ", prefix);
    memset(boundary + prefix, '4', 2 * 257);
    strcpy(boundary + prefix + 2 * 256, "\n");
    CHECK(write_ctl(ctl, boundary) == 0);
    count = collect_events(ev, 1, -1, 1, 2000);
    CHECK(count == 1 && ev[0].kind == PRESENT_EV_TEXT);
    if (count == 1 && ev[0].kind == PRESENT_EV_TEXT) {
        const isws_text_t *t = &ev[0].u.text;
        char expected[256];
        memset(expected, 'D', sizeof(expected)); /* 44 hex */
        CHECK(t->kind == ISWS_TEXT_COMMIT && t->count == sizeof(expected));
        CHECK(t->utf8_len == sizeof(expected) && memcmp(t->utf8, expected, sizeof(expected)) == 0);
    }
    strcpy(boundary + prefix + 2 * 256, "44\n");
    CHECK(write_ctl(ctl, boundary) == 0); /* 257 bytes, below FIFO line limit */

    static const char bad[] = "text marked 0\ntext commit gg\ntext commit 41 42\n"
        "text marked 00\ntext commit 410042\ntext marked c0af\ntext marked eda080\n"
        "text marked f4908080\ntext marked f09f98\ntext commit\ntext unmark 41\n"
        "text commit 41\0junk\n";
    CHECK(write_ctl_bytes(ctl, bad, sizeof(bad) - 1) == 0);
    char overlong[1100];
    memset(overlong, 'a', 1023);
    memcpy(overlong, "text commit ", prefix);
    strcpy(overlong + 1023, "text commit 41\n"); /* suffix is not a command */
    CHECK(write_ctl(ctl, overlong) == 0);

    /* All invalid lines must be gone. Batch operations and a normal tap:
     * the client copies kinds/counts, but its receive buffer for UTF-8 is borrowed. */
    CHECK(write_ctl(ctl, "text marked f09f9880\ntext marked 65cc81\ntext unmark\n"
                         "text commit 200a\ntap 720 1600\n") == 0);
    count = collect_events(ev, 6, -1, 6, 2000);
    CHECK(count == 6);
    if (count == 6) {
        CHECK(ev[0].kind == PRESENT_EV_TEXT && ev[0].u.text.kind == ISWS_TEXT_MARKED && ev[0].u.text.count == 4);
        CHECK(ev[1].kind == PRESENT_EV_TEXT && ev[1].u.text.kind == ISWS_TEXT_MARKED && ev[1].u.text.count == 3);
        CHECK(ev[2].kind == PRESENT_EV_TEXT && ev[2].u.text.kind == ISWS_TEXT_UNMARK && ev[2].u.text.utf8_len == 0);
        CHECK(ev[3].kind == PRESENT_EV_TEXT && ev[3].u.text.kind == ISWS_TEXT_COMMIT && ev[3].u.text.count == 2);
        CHECK(ev[4].kind == PRESENT_EV_TOUCH && ev[4].u.touch.action == ISWS_TOUCH_DOWN);
        CHECK(ev[5].kind == PRESENT_EV_TOUCH && ev[5].u.touch.action == ISWS_TOUCH_UP);
        CHECK(ev[5].u.touch.x == 360.0f && ev[5].u.touch.y == 800.0f);
    }
}

/* The following FOCUS packet is a FIFO/stream barrier: any preceding
 * visibility update must have been consumed by the time it is dequeued. */
static void control_then_focus(const char *ctl, const char *commands, uint32_t focused) {
    present_event_t ev;
    CHECK(write_ctl(ctl, commands) == 0);
    CHECK(collect_events(&ev, 1, -1, 1, 2000) == 1 &&
          ev.kind == PRESENT_EV_FOCUS && ev.u.focus.focused == focused);
}

static uint64_t test_visibility_commands(const char *ctl) {
    isws_visibility_t last;
    control_then_focus(ctl, "focus lost\n", 0);
    CHECK(!present_get_visibility(&last)); /* no initial Activity command */
    control_then_focus(ctl, "visibility started\nvisibility started\nfocus lost\n", 0);
    CHECK(present_get_visibility(&last) && last.epoch && last.revision == 1 &&
          last.state == ISWS_VISIBILITY_STARTED);
    uint64_t epoch = last.epoch;
    control_then_focus(ctl, "visibility stopped extra\nfocus gained\n", 1);
    CHECK(present_get_visibility(&last) && last.revision == 1 && last.state == ISWS_VISIBILITY_STARTED);
    control_then_focus(ctl, "visibility stopped\nvisibility stopped\nfocus gained\n", 1);
    CHECK(present_get_visibility(&last) && last.epoch == epoch && last.revision == 2 &&
          last.state == ISWS_VISIBILITY_STOPPED);
    return epoch;
}

int main(void) {
    const char *tmp = getenv("TMPDIR");
    if (!tmp || !tmp[0]) tmp = "build/tmp";
    mkdir(tmp, 0777);

    char sock_name[64];
    char ctl_path[256];
    char out_path[256];
    snprintf(sock_name, sizeof(sock_name), "ioswine-hp-test-%d", (int)getpid());
    snprintf(ctl_path, sizeof(ctl_path), "%s/hp-test-%d.ctl", tmp, (int)getpid());
    snprintf(out_path, sizeof(out_path), "%s/hp-test-%d.png", tmp, (int)getpid());
    unlink(ctl_path);
    unlink(out_path);

    hostpresent_cfg_t cfg = {
        .socket_name = sock_name,
        .ctl_path = ctl_path,
        .out_path = out_path,
        .win_w = 0,
        .win_h = 0
    };
    CHECK(setenv("HOSTPRESENT_TEXT", "1", 1) == 0);
    hostpresent_ctx_t *hp = hostpresent_start(&cfg);
    CHECK(unsetenv("HOSTPRESENT_TEXT") == 0);
    CHECK(hp != NULL);
    if (!hp) return 1;

    present_test_set_socket_name(sock_name);

    const uint32_t W = 720u;
    const uint32_t H = 1600u;
    CHECK(present_init_timeout(W, H, 5000) == 0);
    CHECK(present_connected() == 1);

    /* Wait for INFO (1440x3200 logical window). */
    present_event_t info_ev[4];
    int n_info = collect_events(info_ev, 4, PRESENT_EV_INFO, 1, 2000);
    CHECK(n_info == 1);
    if (n_info == 1) {
        CHECK(info_ev[0].u.info.screen_w == 1440u);
        CHECK(info_ev[0].u.info.screen_h == 3200u);
        CHECK(info_ev[0].u.info.client_w == W);
        CHECK(info_ev[0].u.info.client_h == H);
        CHECK(fabsf(info_ev[0].u.info.scale - 2.0f) < 1e-4f);
        CHECK(fabsf(info_ev[0].u.info.offset_x) < 1e-4f);
        CHECK(fabsf(info_ev[0].u.info.offset_y) < 1e-4f);
        CHECK(info_ev[0].u.info.rotation == 0u);
    }

    /* Draw frame 0 (BGRA premul) and present -> wait for FRAME_DONE. */
    uint8_t *fb0 = present_framebuffer(0);
    CHECK(fb0 != NULL);
    if (fb0) {
        uint32_t *px = (uint32_t *)fb0;
        for (uint32_t i = 0; i < W * H; i++) {
            px[i] = 0xFF112233u;
        }
        px[1] = 0x00000000u; /* transparent pixel -> composited over white */
    }
    CHECK(present_present(0, NULL, 0) == 0);
    int64_t vsync = 0;
    CHECK(present_wait_vsync(&vsync, 5000) == 0);
    CHECK(vsync > 0);
    CHECK(present_last_frame_id() == 0);

    /* Present buffer 1 with a partial damage rect and verify FRAME_DONE id=1. */
    uint8_t *fb1 = present_framebuffer(1);
    CHECK(fb1 != NULL);
    if (fb1) {
        uint32_t *px = (uint32_t *)fb1;
        for (uint32_t i = 0; i < W * H; i++) {
            px[i] = 0xFF112233u;
        }
        px[0] = 0xFF552233u;
    }
    isws_rect_t dmg = { .x = 0, .y = 0, .w = 1, .h = 1 };
    CHECK(present_present(1, &dmg, 1) == 0);
    CHECK(present_wait_vsync(&vsync, 5000) == 0);
    CHECK(present_last_frame_id() == 1);

    /* Shot, then tap at (720, 1600) in 1440x3200 space -> client (360, 800). */
    CHECK(write_ctl(ctl_path, "shot\ntap 720 1600\n") == 0);
    present_event_t tap_evs[8];
    int n_tap = collect_events(tap_evs, 8, PRESENT_EV_TOUCH, 2, 5000);
    CHECK(n_tap == 2);
    verify_png_file(out_path, W, H, "1:1", 0x55);
    if (n_tap == 2) {
        CHECK(tap_evs[0].u.touch.action == ISWS_TOUCH_DOWN);
        CHECK(tap_evs[0].u.touch.pointer_id == 0);
        CHECK(tap_evs[0].u.touch.pointer_count == 1);
        CHECK(fabsf(tap_evs[0].u.touch.x - 360.0f) < 0.05f);
        CHECK(fabsf(tap_evs[0].u.touch.y - 800.0f) < 0.05f);

        CHECK(tap_evs[1].u.touch.action == ISWS_TOUCH_UP);
        CHECK(tap_evs[1].u.touch.pointer_id == 0);
        CHECK(tap_evs[1].u.touch.pointer_count == 1);
        CHECK(fabsf(tap_evs[1].u.touch.x - 360.0f) < 0.05f);
        CHECK(fabsf(tap_evs[1].u.touch.y - 800.0f) < 0.05f);
        CHECK(tap_evs[1].u.touch.timestamp_ns >= tap_evs[0].u.touch.timestamp_ns);
    }

    /* Swipe (200, 1000) -> (1000, 1000) over 50 ms -> client (100,500)..(500,500).
     * 50 ms / 16 = 3 steps -> 1 DOWN + 3 MOVE + 1 UP = 5 events. */
    CHECK(write_ctl(ctl_path, "swipe 200 1000 1000 1000 50\n") == 0);
    present_event_t sw_evs[32];
    int n_sw = collect_events(sw_evs, 32, PRESENT_EV_TOUCH, 5, 2000);
    CHECK(n_sw >= 5);
    if (n_sw >= 5) {
        CHECK(sw_evs[0].u.touch.action == ISWS_TOUCH_DOWN);
        CHECK(fabsf(sw_evs[0].u.touch.x - 100.0f) < 0.05f);
        CHECK(fabsf(sw_evs[0].u.touch.y - 500.0f) < 0.05f);

        for (int i = 1; i < n_sw - 1; i++) {
            CHECK(sw_evs[i].u.touch.action == ISWS_TOUCH_MOVE);
            CHECK(sw_evs[i].u.touch.x >= sw_evs[i - 1].u.touch.x - 0.01f);
            CHECK(fabsf(sw_evs[i].u.touch.y - 500.0f) < 0.05f);
        }

        CHECK(sw_evs[n_sw - 1].u.touch.action == ISWS_TOUCH_UP);
        CHECK(fabsf(sw_evs[n_sw - 1].u.touch.x - 500.0f) < 0.05f);
        CHECK(fabsf(sw_evs[n_sw - 1].u.touch.y - 500.0f) < 0.05f);
    }

    test_text_commands(ctl_path);
    uint64_t epoch = test_visibility_commands(ctl_path);

    /* A fresh path proves a shot completed. A stalled client's second shot
     * must still identify the same PRESENT, even though it is a new file. */
    char next_path[256];
    snprintf(next_path, sizeof(next_path), "%s/hp-%d next.png", tmp, (int)getpid());
    unlink(next_path);
    shot_then_tap(ctl_path, next_path);
    verify_png_file(next_path, W, H, "1:1", 0x55);
    CHECK(unlink(next_path) == 0);

    present_shutdown();
    /* Advance the presenter while detached. Wait for the FIFO dump (atomic
     * rename) before reconnecting, so only a subscription replay can deliver it. */
    char marker[256], commands[512];
    snprintf(marker, sizeof(marker), "%s/hp-offline-%d.log", tmp, (int)getpid());
    unlink(marker);
    snprintf(commands, sizeof(commands), "visibility started\nhaptics %s\n", marker);
    CHECK(write_ctl(ctl_path, commands) == 0);
    int64_t deadline = now_ms() + 2000;
    while (access(marker, F_OK) != 0 && now_ms() < deadline) sleep_ms(5);
    CHECK(unlink(marker) == 0);
    CHECK(present_init_timeout(2, 4, 5000) == 0);
    shot_then_tap(ctl_path, next_path);
    CHECK(access(next_path, F_OK) == -1 && errno == ENOENT);

    /* The new client's first frame reuses ID zero, with different pixels. */
    uint32_t *new_fb = (uint32_t *)present_framebuffer(0);
    CHECK(new_fb != NULL);
    if (new_fb) new_fb[0] = 0xFFAA2233u;
    CHECK(present_present(0, NULL, 0) == 0);
    CHECK(present_wait_vsync(&vsync, 5000) == 0);
    CHECK(present_last_frame_id() == 0);
    isws_visibility_t latest;
    CHECK(present_get_visibility(&latest) && latest.epoch == epoch && latest.revision == 3 &&
          latest.state == ISWS_VISIBILITY_STARTED);
    shot_then_tap(ctl_path, next_path);
    verify_png_file(next_path, 2, 4, "2:0", 0xAA);
    unlink(next_path);

    /* 076: headless haptic receive, log, ctl dump/reset, and legacy peer guard. */
    {
        char hdump_path[256];
        char hcmd[512];
        uint8_t hwire[ISWS_HAPTIC_PAYLOAD_SIZE];
        isws_haptic_t hm, last_h;
        snprintf(hdump_path, sizeof(hdump_path), "%s/hp-haptics-%d.log", tmp, (int)getpid());
        unlink(hdump_path);

        CHECK(present_peer_supports_haptics() == 1);
        CHECK(present_peer_haptic_caps() == ISWS_READY_HAPTIC_CAPS_MASK);

        memset(&hm, 0, sizeof(hm));
        hm.magic = ISWS_HAPTIC_MAGIC;
        hm.version = ISWS_HAPTIC_VERSION;
        hm.flags = ISWS_HAPTIC_FLAG_RESPECT_SYSTEM_SETTINGS;
        hm.effect = ISWS_HAPTIC_EFFECT_IMPACT_MEDIUM;
        hm.requested_effect = ISWS_HAPTIC_EFFECT_IMPACT_MEDIUM;
        hm.source = ISWS_HAPTIC_SOURCE_IMPACT;
        hm.intensity = 0.75f;
        hm.duration_ms = 18u;
        hm.seq = 1u;
        hm.timestamp_ns = 42000000LL;
        CHECK(isws_encode_haptic(hwire, sizeof(hwire), &hm) == ISWS_HAPTIC_PAYLOAD_SIZE);
        CHECK(present_send_haptic(hwire, sizeof(hwire)) == 0);

        /* Present a frame after sending haptic to synchronize client_thread processing. */
        CHECK(present_present(1, NULL, 0) == 0);
        CHECK(present_wait_vsync(&vsync, 5000) == 0);

        CHECK(hostpresent_haptic_count(hp) == 1u);
        memset(&last_h, 0, sizeof(last_h));
        CHECK(hostpresent_last_haptic(hp, &last_h) == 1);
        CHECK(last_h.effect == ISWS_HAPTIC_EFFECT_IMPACT_MEDIUM);
        CHECK(last_h.seq == 1u);
        CHECK(fabsf(last_h.intensity - 0.75f) < 1e-4f);

        /* Control FIFO `haptics <path>` dumps count + event line, synchronized via tap. */
        snprintf(hcmd, sizeof(hcmd), "haptics %s\ntap 720 1600\n", hdump_path);
        CHECK(write_ctl(ctl_path, hcmd) == 0);
        {
            present_event_t sync_evs[2];
            CHECK(collect_events(sync_evs, 2, PRESENT_EV_TOUCH, 2, 5000) == 2);
        }
        {
            FILE *fp = fopen(hdump_path, "r");
            char dump_buf[512];
            size_t dn = 0;
            CHECK(fp != NULL);
            if (fp) {
                dn = fread(dump_buf, 1, sizeof(dump_buf) - 1, fp);
                dump_buf[dn] = '\0';
                fclose(fp);
                CHECK(strstr(dump_buf, "count=1") != NULL);
                CHECK(strstr(dump_buf, "effect=2 requested=2") != NULL);
            }
        }
        /* Control FIFO `haptics-reset` clears recorded haptics. */
        CHECK(write_ctl(ctl_path, "haptics-reset\ntap 720 1600\n") == 0);
        {
            present_event_t sync_evs[2];
            CHECK(collect_events(sync_evs, 2, PRESENT_EV_TOUCH, 2, 5000) == 2);
        }
        CHECK(hostpresent_haptic_count(hp) == 0u);
        unlink(hdump_path);
    }

    present_shutdown();
    present_test_set_socket_name(NULL);
    hostpresent_stop(hp);
    unlink(out_path);
    unlink(ctl_path);

    /* Legacy peer emulation (disable_haptics=1 -> READY.flags=0):
     * present_send_haptic must refuse cleanly (-2) without killing the session. */
    {
        char leg_sock[64];
        char leg_ctl[256];
        char leg_out[256];
        snprintf(leg_sock, sizeof(leg_sock), "ioswine-hp-leg-%d", (int)getpid());
        snprintf(leg_ctl, sizeof(leg_ctl), "%s/hp-leg-%d.ctl", tmp, (int)getpid());
        snprintf(leg_out, sizeof(leg_out), "%s/hp-leg-%d.png", tmp, (int)getpid());
        unlink(leg_ctl);
        unlink(leg_out);
        hostpresent_cfg_t leg_cfg = {
            .socket_name = leg_sock,
            .ctl_path = leg_ctl,
            .out_path = leg_out,
            .disable_haptics = 1
        };
        hostpresent_ctx_t *hp_leg = hostpresent_start(&leg_cfg);
        CHECK(hp_leg != NULL);
        if (hp_leg) {
            uint8_t hwire[ISWS_HAPTIC_PAYLOAD_SIZE];
            isws_haptic_t hm;
            memset(&hm, 0, sizeof(hm));
            hm.magic = ISWS_HAPTIC_MAGIC;
            hm.version = ISWS_HAPTIC_VERSION;
            hm.flags = ISWS_HAPTIC_FLAG_RESPECT_SYSTEM_SETTINGS;
            hm.effect = ISWS_HAPTIC_EFFECT_IMPACT_LIGHT;
            hm.requested_effect = ISWS_HAPTIC_EFFECT_IMPACT_LIGHT;
            hm.source = ISWS_HAPTIC_SOURCE_IMPACT;
            hm.intensity = 1.0f;
            hm.duration_ms = 10u;
            hm.seq = 1u;
            hm.timestamp_ns = 1000LL;
            CHECK(isws_encode_haptic(hwire, sizeof(hwire), &hm) == ISWS_HAPTIC_PAYLOAD_SIZE);

            present_test_set_socket_name(leg_sock);
            CHECK(present_init_timeout(64, 64, 5000) == 0);
            CHECK(present_peer_supports_haptics() == 0);
            CHECK(present_peer_haptic_caps() == 0u);
            CHECK(present_send_haptic(hwire, sizeof(hwire)) == -2);
            /* Session MUST remain alive after suppressed haptic! */
            CHECK(present_connected() == 1);
            CHECK(present_present(0, NULL, 0) == 0);
            CHECK(present_wait_vsync(&vsync, 5000) == 0);
            CHECK(hostpresent_haptic_count(hp_leg) == 0u);
            present_event_t info;
            CHECK(collect_events(&info, 1, PRESENT_EV_INFO, 1, 2000) == 1);
            control_then_focus(leg_ctl, "visibility stopped\nfocus lost\n", 0);
            CHECK(present_get_visibility(&latest) && latest.epoch == epoch && latest.revision == 3 &&
                  latest.state == ISWS_VISIBILITY_STARTED); /* no publication to this legacy guest */
            present_shutdown();
            present_test_set_socket_name(NULL);
            hostpresent_stop(hp_leg);
        }
        unlink(leg_ctl);
        unlink(leg_out);
    }

    /* Verify IOSWINE_SURFACE_SOCKET env var in present.c without test hook.
     * Also exercise custom vsync_hz (30 Hz) steady vsync timestamps. */
    char env_sock[64];
    char env_ctl[256];
    char env_out[256];
    snprintf(env_sock, sizeof(env_sock), "ioswine-hp-env-%d", (int)getpid());
    snprintf(env_ctl, sizeof(env_ctl), "%s/hp-env-%d.ctl", tmp, (int)getpid());
    snprintf(env_out, sizeof(env_out), "%s/hp-env-%d.png", tmp, (int)getpid());
    unlink(env_ctl);
    unlink(env_out);
    hostpresent_cfg_t cfg2 = {
        .socket_name = env_sock,
        .ctl_path = env_ctl,
        .out_path = env_out,
        .win_w = 0,
        .win_h = 0,
        .vsync_hz = 30
    };
    hostpresent_ctx_t *hp2 = hostpresent_start(&cfg2);
    CHECK(hp2 != NULL);
    if (hp2) {
        CHECK(setenv("IOSWINE_SURFACE_SOCKET", env_sock, 1) == 0);
        CHECK(present_init_timeout(W, H, 5000) == 0);
        CHECK(present_connected() == 1);
        int64_t v0 = 0, v1 = 0;
        CHECK(present_present(0, NULL, 0) == 0);
        CHECK(present_wait_vsync(&v0, 5000) == 0);
        sleep_ms(50);
        CHECK(present_present(1, NULL, 0) == 0);
        CHECK(present_wait_vsync(&v1, 5000) == 0);
        CHECK(v0 > 0);
        CHECK(v1 > v0);
        /* At 30 Hz (period 33333333 ns), a 50 ms wait spans >= 1 period. */
        CHECK((v1 - v0) >= 30000000LL);
        /* This presenter started with text injection disabled (the default). */
        present_event_t ev[2];
        CHECK(collect_events(ev, 1, PRESENT_EV_INFO, 1, 2000) == 1);
        CHECK(write_ctl(env_ctl, "text marked 41\ntext commit 42\ntext unmark\ntap 720 1600\n") == 0);
        CHECK(collect_events(ev, 2, -1, 2, 2000) == 2 &&
              ev[0].kind == PRESENT_EV_TOUCH && ev[1].kind == PRESENT_EV_TOUCH);
        control_then_focus(env_ctl, "visibility started\nfocus lost\n", 0);
        CHECK(present_get_visibility(&latest) && latest.epoch && latest.epoch != epoch &&
              latest.revision == 1 && latest.state == ISWS_VISIBILITY_STARTED);
        present_shutdown();
        unsetenv("IOSWINE_SURFACE_SOCKET");
        hostpresent_stop(hp2);
    }
    unlink(env_ctl);
    unlink(env_out);

    printf("hostpresent_test: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
