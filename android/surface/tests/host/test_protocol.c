/*
 * Host unit test for the ioswine-surface protocol (protocol.c).
 * Plain `cc`, no NDK, no Android headers:
 *   cc -std=c11 -Wall -Wextra -I ../../src/common test_protocol.c \
 *      ../../src/common/protocol.c -o test_protocol -lm && ./test_protocol
 *
 * Covers: LE helpers, header encode/decode, round-trip of every message
 * type, malformed-input rejection, HELLO validation, memfd size,
 * coordinate mapping (screen<->client, letterbox), damage clipping.
 */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <math.h>
#include "protocol.h"

static int g_failures = 0;
static int g_checks = 0;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        g_failures++; \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

#define CHECK_FLOAT_EQ(a, b) CHECK(fabsf((a) - (b)) < 1e-4f)

static void test_le_helpers(void) {
    uint8_t buf[16];
    isws_wr_u16le(buf, 0x1234);
    CHECK(buf[0] == 0x34 && buf[1] == 0x12);
    CHECK(isws_rd_u16le(buf) == 0x1234);
    isws_wr_u32le(buf, 0xdeadbeefu);
    CHECK(buf[0] == 0xef && buf[3] == 0xde);
    CHECK(isws_rd_u32le(buf) == 0xdeadbeefu);
    isws_wr_u64le(buf, 0x0123456789abcdefULL);
    CHECK(buf[0] == 0xef && buf[7] == 0x01);
    CHECK(isws_rd_u64le(buf) == 0x0123456789abcdefULL);
    isws_wr_i64le(buf, -123456789012345LL);
    CHECK(isws_rd_i64le(buf) == -123456789012345LL);
    isws_wr_f32le(buf, 3.5f);
    CHECK_FLOAT_EQ(isws_rd_f32le(buf), 3.5f);
    /* Unaligned access must work (buf+1). */
    isws_wr_u32le(buf + 1, 0x11223344u);
    CHECK(isws_rd_u32le(buf + 1) == 0x11223344u);
}

static void test_header(void) {
    uint8_t hdr[ISWS_HEADER_SIZE];
    CHECK(isws_encode_header(hdr, ISWS_MSG_PRESENT, 0, 123) == ISWS_HEADER_SIZE);
    uint16_t type, flags;
    uint32_t len;
    CHECK(isws_decode_header(hdr, sizeof(hdr), &type, &flags, &len) == 0);
    CHECK(type == ISWS_MSG_PRESENT && flags == 0 && len == 123);
    /* Bad magic. */
    hdr[0] ^= 0xff;
    CHECK(isws_decode_header(hdr, sizeof(hdr), &type, &flags, &len) == -1);
    hdr[0] ^= 0xff;
    /* Length over the cap. */
    isws_wr_u32le(hdr + 8, ISWS_MAX_PAYLOAD + 1);
    CHECK(isws_decode_header(hdr, sizeof(hdr), &type, &flags, &len) == -2);
    /* Short buffer. */
    CHECK(isws_decode_header(hdr, 5, &type, &flags, &len) == -1);
}

static void test_hello(void) {
    isws_hello_t h = { .version = ISWS_VERSION, .width = 1080,
                       .height = 2400, .stride = 1080 * 4,
                       .format = ISWS_FORMAT_BGRA8888_PREMUL, .flags = 0 };
    uint8_t buf[64];
    size_t n = isws_encode_hello(buf, sizeof(buf), &h);
    CHECK(n == ISWS_HELLO_PAYLOAD_SIZE);
    isws_hello_t h2;
    CHECK(isws_decode_hello(buf, n, &h2) == 0);
    CHECK(memcmp(&h, &h2, sizeof(h)) == 0);
    CHECK(isws_validate_hello(&h) == ISWS_ERR_NONE);
    CHECK(isws_memfd_size(&h) == (uint64_t)1080 * 4 * 2400 * 2);
    /* Wrong payload length rejected. */
    CHECK(isws_decode_hello(buf, n - 1, &h2) != 0);
    CHECK(isws_decode_hello(buf, n + 1, &h2) != 0);
    /* Too small output buffer. */
    CHECK(isws_encode_hello(buf, 10, &h) == 0);
    /* Validation failures. */
    isws_hello_t bad = h;
    bad.version = 99;
    CHECK(isws_validate_hello(&bad) == ISWS_ERR_VERSION);
    bad = h; bad.width = 0;
    CHECK(isws_validate_hello(&bad) == ISWS_ERR_BAD_HELLO);
    bad = h; bad.width = ISWS_MAX_WIDTH + 1;
    CHECK(isws_validate_hello(&bad) == ISWS_ERR_BAD_HELLO);
    bad = h; bad.height = 0;
    CHECK(isws_validate_hello(&bad) == ISWS_ERR_BAD_HELLO);
    bad = h; bad.stride = h.width * 4 - 4; /* smaller than width*4 */
    CHECK(isws_validate_hello(&bad) == ISWS_ERR_BAD_HELLO);
    bad = h; bad.stride = h.width * 4 + 2; /* not a multiple of 4 */
    CHECK(isws_validate_hello(&bad) == ISWS_ERR_BAD_HELLO);
    bad = h; bad.format = 2;
    CHECK(isws_validate_hello(&bad) == ISWS_ERR_BAD_HELLO);
    bad = h; bad.flags = 1;
    CHECK(isws_validate_hello(&bad) == ISWS_ERR_BAD_HELLO);
    bad = h; bad.stride = ISWS_MAX_STRIDE + 4;
    CHECK(isws_validate_hello(&bad) == ISWS_ERR_BAD_HELLO);
    CHECK(isws_memfd_size(&bad) == 0);
}

static void test_present(void) {
    isws_present_t p;
    memset(&p, 0, sizeof(p));
    p.frame_id = 0x1122334455667788ULL;
    p.buffer_index = 1;
    p.damage_count = 2;
    p.damage[0] = (isws_rect_t){ .x = 10, .y = 20, .w = 100, .h = 50 };
    p.damage[1] = (isws_rect_t){ .x = -5, .y = -5, .w = 30, .h = 30 };
    uint8_t buf[512];
    size_t n = isws_encode_present(buf, sizeof(buf), &p);
    CHECK(n == 16 + 16 * 2);
    isws_present_t p2;
    CHECK(isws_decode_present(buf, n, &p2) == 0);
    CHECK(p2.frame_id == p.frame_id && p2.buffer_index == 1 && p2.damage_count == 2);
    CHECK(p2.damage[0].x == 10 && p2.damage[0].w == 100);
    CHECK(p2.damage[1].x == -5 && p2.damage[1].h == 30);
    /* Zero damage = whole frame. */
    p.damage_count = 0;
    n = isws_encode_present(buf, sizeof(buf), &p);
    CHECK(n == 16);
    CHECK(isws_decode_present(buf, n, &p2) == 0 && p2.damage_count == 0);
    /* Malformed: truncated, extra bytes, too many rects, bad buffer index. */
    CHECK(isws_decode_present(buf, 15, &p2) != 0);
    CHECK(isws_decode_present(buf, n + 1, &p2) != 0);
    isws_wr_u32le(buf + 8, ISWS_NUM_BUFFERS);
    CHECK(isws_decode_present(buf, n, &p2) != 0);
    isws_wr_u32le(buf + 8, 0);
    uint8_t bad[64];
    memset(bad, 0, sizeof(bad));
    isws_wr_u64le(bad, 1);
    isws_wr_u32le(bad + 12, ISWS_MAX_DAMAGE + 1);
    CHECK(isws_decode_present(bad, sizeof(bad), &p2) != 0);
    /* Encode rejects too many rects / small buffer. */
    p.damage_count = ISWS_MAX_DAMAGE + 1;
    CHECK(isws_encode_present(buf, sizeof(buf), &p) == 0);
    p.damage_count = 2;
    CHECK(isws_encode_present(buf, 10, &p) == 0);
}

static void test_simple_messages(void) {
    uint8_t buf[256];
    /* READY */
    isws_ready_t r = { .version = 1, .flags = 0, .max_in_flight = 2 }, r2;
    size_t n = isws_encode_ready(buf, sizeof(buf), &r);
    CHECK(n == ISWS_READY_PAYLOAD_SIZE);
    CHECK(isws_decode_ready(buf, n, &r2) == 0);
    CHECK(r2.version == 1 && r2.max_in_flight == 2);
    CHECK(isws_decode_ready(buf, n - 1, &r2) != 0);
    /* FRAME_DONE */
    isws_frame_done_t d = { .frame_id = 42, .vsync_ns = 123456789, .status = 0 }, d2;
    n = isws_encode_frame_done(buf, sizeof(buf), &d);
    CHECK(n == ISWS_FRAME_DONE_PAYLOAD_SIZE);
    CHECK(isws_decode_frame_done(buf, n, &d2) == 0);
    CHECK(d2.frame_id == 42 && d2.vsync_ns == 123456789 && d2.status == 0);
    CHECK(isws_decode_frame_done(buf, 10, &d2) != 0);
    isws_wr_u32le(buf + 16, 2); /* bad status */
    CHECK(isws_decode_frame_done(buf, n, &d2) != 0);
    isws_wr_u32le(buf + 16, 0);
    /* TOUCH */
    isws_touch_t t = { .action = ISWS_TOUCH_DOWN, .pointer_id = 3,
                       .pointer_count = 2, .x = 123.5f, .y = 456.25f,
                       .timestamp_ns = -7 }, t2;
    n = isws_encode_touch(buf, sizeof(buf), &t);
    CHECK(n == ISWS_TOUCH_PAYLOAD_SIZE);
    CHECK(isws_decode_touch(buf, n, &t2) == 0);
    CHECK(t2.action == ISWS_TOUCH_DOWN && t2.pointer_id == 3);
    CHECK_FLOAT_EQ(t2.x, 123.5f);
    CHECK_FLOAT_EQ(t2.y, 456.25f);
    CHECK(t2.timestamp_ns == -7);
    /* TOUCH rejects bad action / pointer id / count. */
    isws_wr_u32le(buf + 0, 99);
    CHECK(isws_decode_touch(buf, n, &t2) != 0);
    isws_wr_u32le(buf + 0, ISWS_TOUCH_MOVE);
    isws_wr_u32le(buf + 4, ISWS_MAX_POINTERS);
    CHECK(isws_decode_touch(buf, n, &t2) != 0);
    isws_wr_u32le(buf + 4, 0);
    isws_wr_u32le(buf + 8, 0); /* pointer_count 0 rejected */
    CHECK(isws_decode_touch(buf, n, &t2) != 0);
    isws_wr_u32le(buf + 8, ISWS_MAX_POINTERS + 1);
    CHECK(isws_decode_touch(buf, n, &t2) != 0);
    /* KEY */
    isws_key_t k = { .keycode = ISWS_KEY_BACK, .action = ISWS_KEY_ACTION_UP,
                     .timestamp_ns = 999 }, k2;
    n = isws_encode_key(buf, sizeof(buf), &k);
    CHECK(n == ISWS_KEY_PAYLOAD_SIZE);
    CHECK(isws_decode_key(buf, n, &k2) == 0);
    CHECK(k2.keycode == ISWS_KEY_BACK && k2.action == ISWS_KEY_ACTION_UP);
    isws_wr_u32le(buf + 4, 7);
    CHECK(isws_decode_key(buf, n, &k2) != 0);
    /* INFO */
    isws_info_t info = { .screen_w = 1080, .screen_h = 2400, .client_w = 1080,
                         .client_h = 2400, .scale = 1.0f, .offset_x = 0,
                         .offset_y = 0, .rotation = 0 }, info2;
    n = isws_encode_info(buf, sizeof(buf), &info);
    CHECK(n == ISWS_INFO_PAYLOAD_SIZE);
    CHECK(isws_decode_info(buf, n, &info2) == 0);
    CHECK(info2.screen_w == 1080 && info2.rotation == 0);
    CHECK_FLOAT_EQ(info2.scale, 1.0f);
    isws_wr_f32le(buf + 16, 0.0f); /* scale 0 */
    CHECK(isws_decode_info(buf, n, &info2) != 0);
    isws_wr_f32le(buf + 16, 1.0f);
    isws_wr_u32le(buf + 0, 0); /* screen_w 0 */
    CHECK(isws_decode_info(buf, n, &info2) != 0);
    isws_wr_u32le(buf + 0, 1080);
    isws_wr_u32le(buf + 28, 45); /* bad rotation */
    CHECK(isws_decode_info(buf, n, &info2) != 0);
    /* FOCUS */
    isws_focus_t f = { .focused = 1, .reserved = 0 }, f2;
    n = isws_encode_focus(buf, sizeof(buf), &f);
    CHECK(n == ISWS_FOCUS_PAYLOAD_SIZE);
    CHECK(isws_decode_focus(buf, n, &f2) == 0 && f2.focused == 1);
    isws_wr_u32le(buf + 0, 2);
    CHECK(isws_decode_focus(buf, n, &f2) != 0);
    /* ERROR */
    const char *msg = "something broke";
    n = isws_encode_error(buf, sizeof(buf), ISWS_ERR_BAD_HELLO, msg, strlen(msg));
    CHECK(n == 4 + strlen(msg));
    uint32_t code;
    const uint8_t *mout;
    size_t mlen;
    CHECK(isws_decode_error(buf, n, &code, &mout, &mlen) == 0);
    CHECK(code == ISWS_ERR_BAD_HELLO && mlen == strlen(msg));
    CHECK(memcmp(mout, msg, mlen) == 0);
    CHECK(isws_decode_error(buf, 3, &code, &mout, &mlen) != 0);
    /* ERROR with an empty message. */
    n = isws_encode_error(buf, sizeof(buf), ISWS_ERR_NONE, "", 0);
    CHECK(n == 4);
    CHECK(isws_decode_error(buf, n, &code, &mout, &mlen) == 0 && mlen == 0);
}

static void test_mapping(void) {
    isws_info_t m;
    /* Exact fit: 1080x2400 client on a 1080x2400 screen. */
    CHECK(isws_compute_mapping(1080, 2400, 1080, 2400, 0, &m) == 0);
    CHECK_FLOAT_EQ(m.scale, 1.0f);
    CHECK_FLOAT_EQ(m.offset_x, 0.0f);
    CHECK_FLOAT_EQ(m.offset_y, 0.0f);
    /* iPhone-ish 1170x2532 client on a 1440x3200 screen: scale by width. */
    CHECK(isws_compute_mapping(1440, 3200, 1170, 2532, 0, &m) == 0);
    CHECK_FLOAT_EQ(m.scale, 1440.0f / 1170.0f);
    CHECK_FLOAT_EQ(m.offset_x, 0.0f);
    CHECK(m.offset_y > 0.0f); /* letterbox top/bottom */
    /* Wide client on a tall screen: scale by width (0.54), the frame
     * exactly fills the screen width, bars top/bottom. */
    CHECK(isws_compute_mapping(1080, 2400, 2000, 1000, 0, &m) == 0);
    CHECK_FLOAT_EQ(m.scale, 1080.0f / 2000.0f);
    CHECK_FLOAT_EQ(m.offset_x, 0.0f);
    CHECK_FLOAT_EQ(m.offset_y, (2400.0f - 1000.0f * 0.54f) * 0.5f);
    /* Zero dimensions / bad rotation rejected. */
    CHECK(isws_compute_mapping(0, 2400, 1080, 2400, 0, &m) != 0);
    CHECK(isws_compute_mapping(1080, 2400, 1080, 0, 0, &m) != 0);
    CHECK(isws_compute_mapping(1080, 2400, 1080, 2400, 45, &m) != 0);

    /* Round-trip: client -> screen -> client. The painted origin is
     * the integer dest rect, not the float offset: offset_y here is
     * 41.846 (pre-rounding) while the blit starts at the rounded row
     * 42, so comparing the screen point against m.offset_y can never
     * be exact and a 1 px tolerance there would hide a real off-by-one
     * in the rect. The contract is exact through the dest rect, so
     * the origin is asserted against isws_dest_rect itself, and the
     * round-trip/centre checks below use a 0.01 px tolerance (float
     * round-trip error here is 0.0002 px at most, measured). */
    CHECK(isws_compute_mapping(1440, 3200, 1170, 2532, 0, &m) == 0);
    float sx, sy, cx, cy;
    int32_t x0, y0, x1, y1;
    isws_dest_rect(&m, &x0, &y0, &x1, &y1);
    CHECK(x0 == 0 && y0 == 42 && x1 == 1440 && y1 == 3158);
    isws_client_to_screen(&m, 0.0f, 0.0f, &sx, &sy);
    CHECK_FLOAT_EQ(sx, (float)x0);
    CHECK_FLOAT_EQ(sy, (float)y0);
    CHECK(isws_screen_to_client(&m, sx, sy, &cx, &cy) == 0);
    CHECK_FLOAT_EQ(cx, 0.0f);
    CHECK_FLOAT_EQ(cy, 0.0f);
    isws_client_to_screen(&m, 1169.0f, 2531.0f, &sx, &sy);
    CHECK(isws_screen_to_client(&m, sx, sy, &cx, &cy) == 0);
    CHECK(fabsf(cx - 1169.0f) < 0.01f && fabsf(cy - 2531.0f) < 0.01f);
    /* A point in the letterbox bar is reported outside and clamped. */
    CHECK(isws_screen_to_client(&m, 720.0f, 2.0f, &cx, &cy) == -1);
    CHECK_FLOAT_EQ(cy, 0.0f);
    /* Centre of the screen maps to the centre of the client frame. */
    CHECK(isws_screen_to_client(&m, 720.0f, 1600.0f, &cx, &cy) == 0);
    CHECK(fabsf(cx - 585.0f) < 0.01f);
    CHECK(fabsf(cy - 1266.0f) < 0.01f);
}

static void test_damage(void) {
    isws_rect_t out;
    /* Fully inside: unchanged. */
    CHECK(isws_clip_damage(&(isws_rect_t){ 10, 20, 100, 50 }, 1080, 2400, &out) == 0);
    CHECK(out.x == 10 && out.y == 20 && out.w == 100 && out.h == 50);
    /* Negative origin clipped. */
    CHECK(isws_clip_damage(&(isws_rect_t){ -10, -20, 30, 40 }, 1080, 2400, &out) == 0);
    CHECK(out.x == 0 && out.y == 0 && out.w == 20 && out.h == 20);
    /* Overflowing the right/bottom edge clipped. */
    CHECK(isws_clip_damage(&(isws_rect_t){ 1000, 2300, 200, 200 }, 1080, 2400, &out) == 0);
    CHECK(out.w == 80 && out.h == 100);
    /* Fully outside / empty rejected. */
    CHECK(isws_clip_damage(&(isws_rect_t){ 2000, 0, 10, 10 }, 1080, 2400, &out) != 0);
    CHECK(isws_clip_damage(&(isws_rect_t){ 0, 0, 0, 10 }, 1080, 2400, &out) != 0);
    CHECK(isws_clip_damage(&(isws_rect_t){ -50, -50, 10, 10 }, 1080, 2400, &out) != 0);

    /* expand_damage: count 0 -> whole frame. */
    isws_present_t p;
    memset(&p, 0, sizeof(p));
    isws_rect_t rects[ISWS_MAX_DAMAGE];
    CHECK(isws_expand_damage(&p, 1080, 2400, rects) == 1);
    CHECK(rects[0].w == 1080 && rects[0].h == 2400);
    /* Mixed list: one good, one empty, one partially clipped. */
    p.damage_count = 3;
    p.damage[0] = (isws_rect_t){ 0, 0, 10, 10 };
    p.damage[1] = (isws_rect_t){ 5000, 5000, 10, 10 }; /* dropped */
    p.damage[2] = (isws_rect_t){ -5, 100, 20, 10 };    /* clipped to 15x10 */
    size_t n = isws_expand_damage(&p, 1080, 2400, rects);
    CHECK(n == 2);
    CHECK(rects[0].w == 10 && rects[0].h == 10);
    CHECK(rects[1].x == 0 && rects[1].w == 15 && rects[1].h == 10);
}

static void test_haptic(void) {
    uint8_t buf[64];
    isws_haptic_t h, out;
    size_t n;

    /* Direct haptic event round-trip + explicit ASCII "HPTC" LE magic check. */
    memset(&h, 0, sizeof(h));
    h.magic = ISWS_HAPTIC_MAGIC;
    h.version = ISWS_HAPTIC_VERSION;
    h.flags = ISWS_HAPTIC_FLAG_RESPECT_SYSTEM_SETTINGS;
    h.effect = ISWS_HAPTIC_EFFECT_IMPACT_MEDIUM;
    h.requested_effect = ISWS_HAPTIC_EFFECT_IMPACT_MEDIUM;
    h.source = ISWS_HAPTIC_SOURCE_IMPACT;
    h.reserved = 0u;
    h.intensity = 0.75f;
    h.duration_ms = 18u;
    h.seq = 1u;
    h.timestamp_ns = 987654321LL;

    n = isws_encode_haptic(buf, sizeof(buf), &h);
    CHECK(n == ISWS_HAPTIC_PAYLOAD_SIZE);
    /* Exact little-endian ASCII "HPTC" bytes: 'H','P','T','C' */
    CHECK(buf[0] == 'H' && buf[1] == 'P' && buf[2] == 'T' && buf[3] == 'C');
    CHECK(memcmp(buf, "HPTC", 4) == 0);
    CHECK(isws_decode_haptic(buf, n, &out) == 0);
    CHECK(out.magic == ISWS_HAPTIC_MAGIC && out.version == 1u);
    CHECK(out.effect == h.effect && out.requested_effect == h.requested_effect);
    CHECK(out.source == h.source && out.flags == h.flags);
    CHECK_FLOAT_EQ(out.intensity, 0.75f);
    CHECK(out.duration_ms == 18u && out.seq == 1u && out.timestamp_ns == 987654321LL);

    /* Fallback event round-trip. */
    h.flags = ISWS_HAPTIC_FLAG_RESPECT_SYSTEM_SETTINGS | ISWS_HAPTIC_FLAG_FALLBACK;
    h.effect = ISWS_HAPTIC_EFFECT_IMPACT_HEAVY;
    h.requested_effect = ISWS_HAPTIC_EFFECT_IMPACT_RIGID;
    CHECK(isws_encode_haptic(buf, sizeof(buf), &h) == ISWS_HAPTIC_PAYLOAD_SIZE);
    CHECK(isws_decode_haptic(buf, ISWS_HAPTIC_PAYLOAD_SIZE, &out) == 0);
    CHECK(out.effect == ISWS_HAPTIC_EFFECT_IMPACT_HEAVY &&
          out.requested_effect == ISWS_HAPTIC_EFFECT_IMPACT_RIGID);

    /* Strict flag rejections: missing RESPECT_SYSTEM_SETTINGS, unknown flag,
     * mismatched FROM_SYSTEM_SOUND, mismatched FALLBACK. */
    {
        isws_haptic_t bad = h;
        bad.flags = ISWS_HAPTIC_FLAG_FALLBACK; /* missing RESPECT_SYSTEM_SETTINGS */
        CHECK(isws_encode_haptic(buf, sizeof(buf), &bad) == 0);
        bad = h;
        bad.flags |= 0x0008u; /* unknown flag */
        CHECK(isws_encode_haptic(buf, sizeof(buf), &bad) == 0);
        bad = h;
        bad.flags |= ISWS_HAPTIC_FLAG_FROM_SYSTEM_SOUND; /* source is IMPACT */
        CHECK(isws_encode_haptic(buf, sizeof(buf), &bad) == 0);
        bad = h;
        bad.source = ISWS_HAPTIC_SOURCE_SYSTEM_SOUND; /* missing FROM_SYSTEM_SOUND */
        CHECK(isws_encode_haptic(buf, sizeof(buf), &bad) == 0);
        bad.flags |= ISWS_HAPTIC_FLAG_FROM_SYSTEM_SOUND;
        CHECK(isws_encode_haptic(buf, sizeof(buf), &bad) == ISWS_HAPTIC_PAYLOAD_SIZE);
    }

    /* Wire decode rejections: short length, bad magic, -0.0f intensity, NaN. */
    CHECK(isws_decode_haptic(buf, ISWS_HAPTIC_PAYLOAD_SIZE - 1u, &out) != 0);
    {
        uint8_t bad[ISWS_HAPTIC_PAYLOAD_SIZE];
        memcpy(bad, buf, sizeof(bad));
        bad[0] = 'X';
        CHECK(isws_decode_haptic(bad, sizeof(bad), &out) != 0);
        memcpy(bad, buf, sizeof(bad));
        isws_wr_u32le(bad + 12, 0x80000000u); /* -0.0f */
        CHECK(isws_decode_haptic(bad, sizeof(bad), &out) != 0);
        isws_wr_u32le(bad + 12, 0x7fc00000u); /* NaN */
        CHECK(isws_decode_haptic(bad, sizeof(bad), &out) != 0);
    }

    /* READY capability flags round-trip (legacy 0 and haptics bitmask). */
    {
        isws_ready_t r = {
            .version = ISWS_VERSION,
            .flags = ISWS_READY_FLAG_HAPTICS | ISWS_READY_HAPTIC_CAPS_MASK,
            .max_in_flight = ISWS_MAX_IN_FLIGHT
        };
        isws_ready_t r2;
        CHECK(isws_encode_ready(buf, sizeof(buf), &r) == ISWS_READY_PAYLOAD_SIZE);
        CHECK(isws_decode_ready(buf, ISWS_READY_PAYLOAD_SIZE, &r2) == 0);
        CHECK(r2.flags == r.flags);
    }
}

static void test_visibility_wire(void) {
    uint8_t storage[32];
    uint8_t *buf = storage + 1; /* unaligned */
    const uint8_t golden[] = {8, 7, 6, 5, 4, 3, 2, 1, 9, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0};
    isws_visibility_t source = {UINT64_C(0x0102030405060708), 9, ISWS_VISIBILITY_STARTED};
    isws_visibility_t decoded = {0};
    CHECK(isws_encode_visibility(buf, sizeof(golden), &source) == sizeof(golden));
    CHECK(memcmp(buf, golden, sizeof(golden)) == 0);
    CHECK(isws_decode_visibility(buf, sizeof(golden), &decoded) == 0);
    CHECK(decoded.epoch == source.epoch && decoded.revision == 9 && decoded.state == ISWS_VISIBILITY_STARTED);
    CHECK(isws_encode_visibility(buf, sizeof(golden) - 1, &source) == 0);
    CHECK(isws_decode_visibility(buf, sizeof(golden) - 1, &decoded) == -1);
    CHECK(isws_decode_visibility(buf, sizeof(golden) + 1, &decoded) == -1);
    CHECK(isws_decode_visibility(buf, ISWS_FOCUS_PAYLOAD_SIZE, &decoded) == -1);
    isws_wr_u32le(buf + 16, 2);
    CHECK(isws_decode_visibility(buf, sizeof(golden), &decoded) == -1);
    isws_wr_u32le(buf + 16, ISWS_VISIBILITY_STOPPED);
    isws_wr_u64le(buf + 8, 0);
    CHECK(isws_decode_visibility(buf, sizeof(golden), &decoded) == -1);
    isws_wr_u64le(buf + 8, 9);
    isws_wr_u64le(buf, 0);
    CHECK(isws_decode_visibility(buf, sizeof(golden), &decoded) == -1);
    CHECK(decoded.epoch == source.epoch && decoded.revision == 9 && decoded.state == ISWS_VISIBILITY_STARTED);
}

static void test_visibility_subscription(void) {
    isws_visibility_t activity = {.epoch = 41}; /* no START/STOP observed yet */
    isws_visibility_peer_t peer = {0};
    isws_ready_t ready = {ISWS_VERSION, ISWS_READY_FLAG_HAPTICS | ISWS_READY_HAPTIC_CAPS_MASK, 2};
    uint8_t buf[ISWS_VISIBILITY_PAYLOAD_SIZE];
    CHECK((ready.flags & ISWS_READY_FLAG_VISIBILITY) == 0);
    CHECK(isws_subscribe_visibility(&peer, ready.flags, 0, 0) == -1); /* legacy server */
    ready.flags |= ISWS_READY_FLAG_VISIBILITY;
    CHECK(isws_encode_ready(buf, sizeof(buf), &ready) == ISWS_READY_PAYLOAD_SIZE);
    CHECK(isws_decode_ready(buf, ISWS_READY_PAYLOAD_SIZE, &ready) == 0);
    CHECK((ready.flags & ISWS_READY_FLAG_VISIBILITY) != 0);
    CHECK(isws_subscribe_visibility(&peer, ready.flags, 1, 0) == -1);
    CHECK(isws_subscribe_visibility(&peer, ready.flags, 0, 1) == -1);
    CHECK(!peer.subscribed);
    CHECK(isws_set_visibility(&activity, ISWS_VISIBILITY_STARTED) == 1);
    CHECK(isws_encode_pending_visibility(buf, sizeof(buf), &peer, &activity) == 0); /* legacy client */

    CHECK(isws_subscribe_visibility(&peer, ready.flags, 0, 0) == 0);
    CHECK(isws_encode_pending_visibility(buf, sizeof(buf) - 1, &peer, &activity) == 0);
    CHECK(isws_encode_pending_visibility(buf, sizeof(buf), &peer, &activity) == sizeof(buf));
    CHECK(isws_rd_u64le(buf + 8) == 1 && isws_rd_u32le(buf + 16) == ISWS_VISIBILITY_STARTED);
    CHECK(isws_subscribe_visibility(&peer, ready.flags, 0, 0) == 0);
    CHECK(isws_encode_pending_visibility(buf, sizeof(buf), &peer, &activity) == 0); /* no duplicate replay */

    /* A focus-only interruption is still an ordinary v1 FOCUS packet. */
    isws_focus_t focus = {.focused = 0};
    CHECK(isws_encode_focus(buf, sizeof(buf), &focus) == ISWS_FOCUS_PAYLOAD_SIZE);
    CHECK(isws_encode_pending_visibility(buf, sizeof(buf), &peer, &activity) == 0);
    CHECK(isws_set_visibility(&activity, ISWS_VISIBILITY_STARTED) == 0);
    CHECK(isws_set_visibility(&activity, ISWS_VISIBILITY_STOPPED) == 1);
    CHECK(isws_encode_pending_visibility(buf, sizeof(buf), &peer, &activity) == sizeof(buf));
    CHECK(isws_rd_u64le(buf + 8) == 2 && isws_rd_u32le(buf + 16) == ISWS_VISIBILITY_STOPPED);
    CHECK(isws_set_visibility(&activity, ISWS_VISIBILITY_STOPPED) == 0);
    CHECK(isws_encode_pending_visibility(buf, sizeof(buf), &peer, &activity) == 0);

    /* Replacing the guest clears its subscription, not Activity state. */
    peer = (isws_visibility_peer_t){0};
    CHECK(isws_encode_pending_visibility(buf, sizeof(buf), &peer, &activity) == 0);
    CHECK(isws_subscribe_visibility(&peer, ready.flags, 0, 0) == 0);
    CHECK(isws_encode_pending_visibility(buf, sizeof(buf), &peer, &activity) == sizeof(buf));
    CHECK(isws_rd_u64le(buf) == 41 && isws_rd_u64le(buf + 8) == 2 && isws_rd_u32le(buf + 16) == 0);
    CHECK(isws_set_visibility(&activity, ISWS_VISIBILITY_STARTED) == 1);
    CHECK(isws_encode_pending_visibility(buf, sizeof(buf), &peer, &activity) == sizeof(buf));
    CHECK(isws_rd_u64le(buf + 8) == 3 && isws_rd_u32le(buf + 16) == ISWS_VISIBILITY_STARTED);

    /* Subscribed before the first Android event: no invented STOP. */
    activity = (isws_visibility_t){.epoch = 42};
    peer = (isws_visibility_peer_t){0};
    CHECK(isws_subscribe_visibility(&peer, ready.flags, 0, 0) == 0);
    CHECK(isws_encode_pending_visibility(buf, sizeof(buf), &peer, &activity) == 0);
    CHECK(isws_set_visibility(&activity, ISWS_VISIBILITY_STOPPED) == 1);
    CHECK(isws_encode_pending_visibility(buf, sizeof(buf), &peer, &activity) == sizeof(buf));
    CHECK(isws_rd_u64le(buf + 8) == 1 && isws_rd_u32le(buf + 16) == ISWS_VISIBILITY_STOPPED);
    CHECK(isws_set_visibility(&activity, 99) == -1 && activity.revision == 1);
    activity.revision = UINT64_MAX;
    CHECK(isws_set_visibility(&activity, ISWS_VISIBILITY_STARTED) == -1 && activity.state == ISWS_VISIBILITY_STOPPED);
}

static void test_visibility_reconciliation(void) {
    isws_visibility_t last = {0};
    isws_visibility_t next = {31, 2, ISWS_VISIBILITY_STOPPED};
    CHECK(isws_apply_visibility(&last, &next) == 1); /* first known snapshot */
    CHECK(isws_apply_visibility(&last, &next) == 0); /* reattach */
    next.state = ISWS_VISIBILITY_STARTED;
    CHECK(isws_apply_visibility(&last, &next) == -1); /* same revision conflicts */
    next.revision = 1;
    CHECK(isws_apply_visibility(&last, &next) == 0); /* older delivery */
    CHECK(last.revision == 2 && last.state == ISWS_VISIBILITY_STOPPED);
    next.revision = 3;
    CHECK(isws_apply_visibility(&last, &next) == 1 && last.state == ISWS_VISIBILITY_STARTED);
    next.revision = 5; /* missed STOP/START while disconnected; already started */
    CHECK(isws_apply_visibility(&last, &next) == 0 && last.revision == 5);
    next = (isws_visibility_t){32, 1, ISWS_VISIBILITY_STARTED};
    CHECK(isws_apply_visibility(&last, &next) == 0 && last.epoch == 32 && last.revision == 1);
    next.revision = 2;
    next.state = ISWS_VISIBILITY_STOPPED;
    CHECK(isws_apply_visibility(&last, &next) == 1);
    next = (isws_visibility_t){33, 1, ISWS_VISIBILITY_STARTED};
    CHECK(isws_apply_visibility(&last, &next) == 1); /* replaced presenter, state differs */
    next.epoch = 0;
    CHECK(isws_apply_visibility(&last, &next) == -1 && last.epoch == 33);
}

static void test_docpicker(void) {
    uint8_t buf[ISWS_DOCPICKER_REPLY_MAX_SIZE + 8];
    char sub[ISWS_DOCPICKER_SUBDIR_LEN + 1];

    /* READY flag round-trip. */
    isws_ready_t r = {ISWS_VERSION, ISWS_READY_FLAG_DOCPICKER, 2};
    isws_ready_t r2;
    CHECK(isws_encode_ready(buf, sizeof(buf), &r) == ISWS_READY_PAYLOAD_SIZE);
    CHECK(isws_decode_ready(buf, ISWS_READY_PAYLOAD_SIZE, &r2) == 0);
    CHECK((r2.flags & ISWS_READY_FLAG_DOCPICKER) != 0);

    /* Subdir formatting & validation. */
    CHECK(isws_docpicker_format_subdir(0, sub) == -1);
    CHECK(isws_docpicker_format_subdir(1, sub) == 0);
    CHECK(strcmp(sub, "r0000000000000001") == 0);
    CHECK(isws_docpicker_subdir_valid(sub, ISWS_DOCPICKER_SUBDIR_LEN) == 1);
    CHECK(isws_docpicker_format_subdir(0xdeadbeefcafebabeULL, sub) == 0);
    CHECK(strcmp(sub, "rdeadbeefcafebabe") == 0);
    CHECK(isws_docpicker_subdir_valid(sub, ISWS_DOCPICKER_SUBDIR_LEN) == 1);
    CHECK(isws_docpicker_subdir_valid("r0000000000000000", 17) == 0);
    CHECK(isws_docpicker_subdir_valid("R0000000000000001", 17) == 0);
    CHECK(isws_docpicker_subdir_valid("r000000000000000A", 17) == 0);
    CHECK(isws_docpicker_subdir_valid("../Documents/xxxx", 17) == 0);
    CHECK(isws_docpicker_subdir_valid("r000000000000001", 16) == 0);
    CHECK(isws_docpicker_subdir_valid("r00000000000000001", 18) == 0);

    /* Leaf validation (UTF-8, traversal, controls, bounds). */
    CHECK(isws_docpicker_leaf_valid("Chapter-01.cbz", 14) == 1);
    CHECK(isws_docpicker_leaf_valid("Feather 'v2' \xe6\x9c\xac.ipa", 19) == 1);
    CHECK(isws_docpicker_leaf_valid("", 0) == 0);
    CHECK(isws_docpicker_leaf_valid(".", 1) == 0);
    CHECK(isws_docpicker_leaf_valid("..", 2) == 0);
    CHECK(isws_docpicker_leaf_valid("a/b", 3) == 0);
    CHECK(isws_docpicker_leaf_valid("../secret", 9) == 0);
    CHECK(isws_docpicker_leaf_valid("a\\b", 3) == 0);
    CHECK(isws_docpicker_leaf_valid("a\tb", 3) == 0);
    CHECK(isws_docpicker_leaf_valid("a\x7f" "b", 3) == 0);
    CHECK(isws_docpicker_leaf_valid("a\0b", 3) == 0);
    CHECK(isws_docpicker_leaf_valid("\xc2\x85", 2) == 0); /* C1 control U+0085 */
    CHECK(isws_docpicker_leaf_valid("\xc0\xaf", 2) == 0); /* overlong '/' */
    CHECK(isws_docpicker_leaf_valid("\xed\xa0\x80", 3) == 0); /* UTF-16 surrogate */
    CHECK(isws_docpicker_leaf_valid("\xf4\x90\x80\x80", 4) == 0); /* > U+10FFFF */
    CHECK(isws_docpicker_leaf_valid("\xe6\x9c", 2) == 0); /* truncated UTF-8 */
    char long_leaf[260];
    memset(long_leaf, 'a', sizeof(long_leaf));
    CHECK(isws_docpicker_leaf_valid(long_leaf, 255) == 1);
    CHECK(isws_docpicker_leaf_valid(long_leaf, 256) == 0);

    /* MIME validation. */
    CHECK(isws_docpicker_mime_valid("", 0) == 1);
    CHECK(isws_docpicker_mime_valid("*/*", 3) == 1);
    CHECK(isws_docpicker_mime_valid("application/zip", 15) == 1);
    CHECK(isws_docpicker_mime_valid("badmime", 7) == 0);
    CHECK(isws_docpicker_mime_valid("a/b/c", 5) == 0);
    CHECK(isws_docpicker_mime_valid("text/plain; charset=utf-8", 25) == 0);

    /* DOCPICKER_REQ round-trip and malformed rejection. */
    isws_docpicker_req_t req = {0}, req_out = {0};
    req.request_id = 42;
    req.mode = ISWS_DOCPICKER_MODE_IMPORT;
    req.flags = ISWS_DOCPICKER_REQ_FLAG_MULTIPLE;
    req.mime_len = 3;
    memcpy(req.mime, "*/*", 4);
    size_t n = isws_encode_docpicker_req(buf, sizeof(buf), &req);
    CHECK(n == ISWS_DOCPICKER_REQ_MIN_SIZE + 3);
    CHECK(isws_decode_docpicker_req(buf, n, &req_out) == 0);
    CHECK(req_out.request_id == 42 && req_out.mode == ISWS_DOCPICKER_MODE_IMPORT &&
          req_out.flags == ISWS_DOCPICKER_REQ_FLAG_MULTIPLE && req_out.mime_len == 3 &&
          strcmp(req_out.mime, "*/*") == 0);
    CHECK(isws_decode_docpicker_req(buf, n - 1, &req_out) == -1);
    CHECK(isws_decode_docpicker_req(buf, n + 1, &req_out) == -1);
    req.request_id = 0; CHECK(isws_encode_docpicker_req(buf, sizeof(buf), &req) == 0);
    req.request_id = 42; req.mode = 2; CHECK(isws_encode_docpicker_req(buf, sizeof(buf), &req) == 0);
    req.mode = ISWS_DOCPICKER_MODE_OPEN; req.flags = 0x2;
    CHECK(isws_encode_docpicker_req(buf, sizeof(buf), &req) == 0);
    req.flags = 0; req.mime_len = 0; req.mime[0] = '\0';
    n = isws_encode_docpicker_req(buf, sizeof(buf), &req);
    CHECK(n == ISWS_DOCPICKER_REQ_MIN_SIZE);
    CHECK(isws_decode_docpicker_req(buf, n, &req_out) == 0 &&
          req_out.mode == ISWS_DOCPICKER_MODE_OPEN && req_out.mime_len == 0);

    /* DOCPICKER_REPLY round-trip and strict validation. */
    isws_docpicker_reply_t rep = {0}, rep_out = {0};
    rep.request_id = 7;
    rep.status = ISWS_DOCPICKER_STATUS_OK;
    rep.flags = ISWS_DOCPICKER_REPLY_FLAG_READONLY;
    isws_docpicker_format_subdir(7, rep.subdir);
    rep.subdir_len = ISWS_DOCPICKER_SUBDIR_LEN;
    memcpy(rep.leaf, "book.cbz", 9);
    rep.leaf_len = 8;
    n = isws_encode_docpicker_reply(buf, sizeof(buf), &rep);
    CHECK(n == ISWS_DOCPICKER_REPLY_MIN_SIZE + 17 + 8);
    CHECK(isws_decode_docpicker_reply(buf, n, &rep_out) == 0);
    CHECK(rep_out.request_id == 7 && rep_out.status == ISWS_DOCPICKER_STATUS_OK &&
          rep_out.flags == ISWS_DOCPICKER_REPLY_FLAG_READONLY &&
          strcmp(rep_out.subdir, "r0000000000000007") == 0 &&
          strcmp(rep_out.leaf, "book.cbz") == 0);
    CHECK(isws_decode_docpicker_reply(buf, n - 1, &rep_out) == -1);

    /* Subdir must match request_id (prevents cross-request subdir splicing). */
    isws_docpicker_format_subdir(8, rep.subdir);
    CHECK(isws_encode_docpicker_reply(buf, sizeof(buf), &rep) == 0);
    /* Corrupt wire bytes to mismatch subdir on decode too. */
    isws_docpicker_format_subdir(7, rep.subdir);
    n = isws_encode_docpicker_reply(buf, sizeof(buf), &rep);
    CHECK(n > 0);
    buf[20 + 16] = '8';
    CHECK(isws_decode_docpicker_reply(buf, n, &rep_out) == -1);
    buf[20 + 16] = '7';
    buf[20 + 17] = '/';
    CHECK(isws_decode_docpicker_reply(buf, n, &rep_out) == -1);

    /* Non-OK replies must have zero flags/subdir/leaf. */
    uint32_t non_ok[] = {
        ISWS_DOCPICKER_STATUS_CANCELLED,
        ISWS_DOCPICKER_STATUS_ERROR,
        ISWS_DOCPICKER_STATUS_UNSUPPORTED
    };
    for (size_t i = 0; i < sizeof(non_ok) / sizeof(non_ok[0]); i++) {
        memset(&rep, 0, sizeof(rep));
        rep.request_id = 9;
        rep.status = non_ok[i];
        n = isws_encode_docpicker_reply(buf, sizeof(buf), &rep);
        CHECK(n == ISWS_DOCPICKER_REPLY_MIN_SIZE);
        CHECK(isws_decode_docpicker_reply(buf, n, &rep_out) == 0 &&
              rep_out.request_id == 9 && rep_out.status == non_ok[i] &&
              rep_out.subdir_len == 0 && rep_out.leaf_len == 0);
        rep.flags = ISWS_DOCPICKER_REPLY_FLAG_READONLY;
        CHECK(isws_encode_docpicker_reply(buf, sizeof(buf), &rep) == 0);
    }
}

static void test_safari(void) {
    uint8_t buf[ISWS_SAFARI_OPEN_MAX_SIZE + 32];

    /* READY flag bit 16 (0x10000). */
    isws_ready_t r = {ISWS_VERSION, ISWS_READY_FLAG_SAFARI, 2};
    isws_ready_t r2 = {0};
    CHECK(isws_encode_ready(buf, sizeof(buf), &r) == ISWS_READY_PAYLOAD_SIZE);
    CHECK(isws_decode_ready(buf, ISWS_READY_PAYLOAD_SIZE, &r2) == 0);
    CHECK((r2.flags & ISWS_READY_FLAG_SAFARI) != 0);

    /* Valid http:// and https:// URLs. */
    const char *good_urls[] = {
        "https://aidoku.app/help/guides/getting-started/#installing-a-source",
        "https://example.invalid/guide/#section",
        "http://example.com",
        "HTTP://EXAMPLE.COM/Path?a=1&b=2%203#frag",
        "HTTPS://sub_1.example-host.org:8443/a/b/@user?k=v+1",
        "http://127.0.0.1:8080/test",
        "http://[::1]:8080/ipv6",
        "https://[2001:db8::1]/path",
        "https://user@example.com/ok",
        "https://example.com/%E2%9C%93?q=%2f%2F#%41",
        "https://example.com/a?x=@:/?",
    };
    for (size_t i = 0; i < sizeof(good_urls) / sizeof(good_urls[0]); i++) {
        CHECK(isws_safari_url_valid(good_urls[i], strlen(good_urls[i])) == 1);
    }

    /* Boundary length: exactly ISWS_SAFARI_MAX_URL (2048) allowed; 2049 rejected. */
    char max_url[ISWS_SAFARI_MAX_URL + 8];
    const char *prefix = "https://example.com/";
    size_t plen = strlen(prefix);
    memcpy(max_url, prefix, plen);
    memset(max_url + plen, 'a', ISWS_SAFARI_MAX_URL - plen);
    max_url[ISWS_SAFARI_MAX_URL] = '\0';
    CHECK(isws_safari_url_valid(max_url, ISWS_SAFARI_MAX_URL) == 1);
    max_url[ISWS_SAFARI_MAX_URL] = 'b';
    max_url[ISWS_SAFARI_MAX_URL + 1] = '\0';
    CHECK(isws_safari_url_valid(max_url, ISWS_SAFARI_MAX_URL + 1) == 0);

    /* Disallowed schemes, malformed authorities, controls, whitespace, non-ASCII. */
    const char *bad_urls[] = {
        "",
        "http://",
        "https://",
        "http:/example.com",
        "https:///etc/passwd",
        "https://?query=1",
        "https://#frag",
        "https://:443/",
        "https://example.com:/",
        "https://example.com:0/",
        "https://example.com:65536/",
        "https://example.com:abc/",
        "https://./path",
        "https://../path",
        "https://user@",
        "https://a@b@example.com/",
        "https://[::1",
        "https://[1.2]/path",
        "https://[bad]/path",
        "https://example.com]/path",
        "file:///etc/passwd",
        "FILE:///data/local/tmp/a",
        "content://com.android.providers/1",
        "javascript:alert(1)",
        "JAVASCRIPT:alert(1)",
        "intent://scan/#Intent;scheme=zxing;end",
        "intent:https://example.com",
        "data:text/html,<h1>hi</h1>",
        "about:blank",
        "tel:+1234567890",
        "mailto:user@example.com",
        "ftp://example.com/file",
        "https://example.com/has space",
        " https://example.com/",
        "https://example.com/ ",
        "https://example.com/\tfoo",
        "https://example.com/\r\nX:1",
        "https://example.com/\x01",
        "https://example.com/\x7f",
        "https://example.com/\xc3\xa9",
        "https://example.com/<script>",
        "https://example.com/\"quote\"",
        "https://example.com/\\slash",
        "https://example.com/{brace}",
        "https://example.com/|pipe",
        "https://example.com/`tick`",
        "https://example.com/^hat",
        /* 082 hardening: strict pct-encoding, no gen-delims outside the host. */
        "https://example.com/%",
        "https://example.com/%2",
        "https://example.com/%zz",
        "https://example.com/a%G1",
        "https://example.com/#a#b",
        "https://example.com/[x]",
        "https://example.com/?q=]",
        "https://example.com/#[frag]",
        "https://[::1]/a[b",
    };
    for (size_t i = 0; i < sizeof(bad_urls) / sizeof(bad_urls[0]); i++) {
        CHECK(isws_safari_url_valid(bad_urls[i], strlen(bad_urls[i])) == 0);
    }
    /* Embedded NUL inside length must be rejected. */
    static const char nul_url[] = "https://example.com/\0evil";
    CHECK(isws_safari_url_valid(nul_url, sizeof(nul_url) - 1) == 0);

    /* SAFARI_OPEN round-trip and rejection checks. */
    isws_safari_open_t open_req = {0}, open_out = {0};
    const char *guide = "https://aidoku.app/help/guides/getting-started/#installing-a-source";
    open_req.request_id = 17;
    open_req.flags = 0;
    open_req.url_len = (uint16_t)strlen(guide);
    memcpy(open_req.url, guide, open_req.url_len + 1);
    size_t n = isws_encode_safari_open(buf, sizeof(buf), &open_req);
    CHECK(n == ISWS_SAFARI_OPEN_MIN_SIZE + open_req.url_len);
    CHECK(isws_decode_safari_open(buf, n, &open_out) == 0);
    CHECK(open_out.request_id == 17 && open_out.flags == 0 &&
          open_out.url_len == open_req.url_len &&
          strcmp(open_out.url, guide) == 0);
    CHECK(isws_decode_safari_open(buf, n - 1, &open_out) == -1);
    CHECK(isws_decode_safari_open(buf, n + 1, &open_out) == -1);
    CHECK(isws_encode_safari_open(buf, n - 1, &open_req) == 0);

    /* Corrupt wire URL to disallowed scheme / control / embedded NUL on decode. */
    buf[14] = 'f'; buf[15] = 'i'; buf[16] = 'l'; buf[17] = 'e'; buf[18] = ':';
    CHECK(isws_decode_safari_open(buf, n, &open_out) == -1);
    n = isws_encode_safari_open(buf, sizeof(buf), &open_req);
    CHECK(n > 0);
    buf[n - 1] = '\0';
    CHECK(isws_decode_safari_open(buf, n, &open_out) == -1);
    buf[n - 1] = '\n';
    CHECK(isws_decode_safari_open(buf, n, &open_out) == -1);

    /* Reject request_id == 0, nonzero flags, and bad URLs on encode. */
    open_req.request_id = 0;
    CHECK(isws_encode_safari_open(buf, sizeof(buf), &open_req) == 0);
    open_req.request_id = 17;
    open_req.flags = 1;
    CHECK(isws_encode_safari_open(buf, sizeof(buf), &open_req) == 0);
    open_req.flags = 0;
    strcpy(open_req.url, "javascript:alert(1)");
    open_req.url_len = (uint16_t)strlen(open_req.url);
    CHECK(isws_encode_safari_open(buf, sizeof(buf), &open_req) == 0);

    /* SAFARI_CLOSED round-trip and rejection checks. */
    uint32_t statuses[] = {
        ISWS_SAFARI_STATUS_CLOSED,
        ISWS_SAFARI_STATUS_UNAVAILABLE,
        ISWS_SAFARI_STATUS_ERROR
    };
    for (size_t i = 0; i < sizeof(statuses) / sizeof(statuses[0]); i++) {
        isws_safari_closed_t c = { .request_id = 55 + i, .status = statuses[i], .reserved = 0 };
        isws_safari_closed_t c_out = {0};
        n = isws_encode_safari_closed(buf, sizeof(buf), &c);
        CHECK(n == ISWS_SAFARI_CLOSED_PAYLOAD_SIZE);
        CHECK(isws_decode_safari_closed(buf, n, &c_out) == 0);
        CHECK(c_out.request_id == 55 + i && c_out.status == statuses[i] && c_out.reserved == 0);
        CHECK(isws_decode_safari_closed(buf, n - 1, &c_out) == -1);
        CHECK(isws_decode_safari_closed(buf, n + 1, &c_out) == -1);
    }
    isws_safari_closed_t bad_c = { .request_id = 0, .status = ISWS_SAFARI_STATUS_CLOSED, .reserved = 0 };
    CHECK(isws_encode_safari_closed(buf, sizeof(buf), &bad_c) == 0);
    bad_c.request_id = 1; bad_c.status = 3;
    CHECK(isws_encode_safari_closed(buf, sizeof(buf), &bad_c) == 0);
    bad_c.status = 0; bad_c.reserved = 1;
    CHECK(isws_encode_safari_closed(buf, sizeof(buf), &bad_c) == 0);
}

/* AuthSessionProbe cookie step 1: Google reversed-client-id scheme with a
 * 2500-byte code must round-trip AUTH_DONE and match the pinned scheme, while
 * the initial AUTH_OPEN authorize URL is bounded by ISWS_AUTH_MAX_URL (the
 * presenter's buildAuthTabIntent uses the same 8192-byte limit). */
static void test_auth_google_long_callback(void) {
    static const char scheme[] =
        "com.googleusercontent.apps.1062961139910-tjdcpu6g9ocbglsuhqdn3qdlo0d382id";
    static isws_auth_open_t req, dec;
    static isws_auth_done_t done, dd;
    static uint8_t buf[ISWS_AUTH_OPEN_MAX_SIZE];
    size_t n, i;

    memset(&req, 0, sizeof(req));
    req.request_id = 7;
    req.callback_type = ISWS_AUTH_CALLBACK_CUSTOM_SCHEME;
    memcpy(req.callback_a, scheme, sizeof(scheme) - 1u);
    req.callback_a_len = (uint16_t)(sizeof(scheme) - 1u);
    n = (size_t)snprintf(req.url, sizeof(req.url), "http://127.0.0.1:8765/login");
    req.url_len = (uint16_t)n;
    n = isws_encode_auth_open(buf, sizeof(buf), &req);
    CHECK(n > 0 && isws_decode_auth_open(buf, n, &dec) == 0);

    memset(&done, 0, sizeof(done));
    done.request_id = 7;
    done.status = ISWS_AUTH_STATUS_OK;
    n = (size_t)snprintf(done.url, sizeof(done.url), "%s:/oauth2redirect/google?code=", scheme);
    for (i = 0; i < 2500u; i++) done.url[n++] = (char)('a' + (i % 26u));
    n += (size_t)snprintf(done.url + n, sizeof(done.url) - n, "&state=step1");
    done.url_len = (uint16_t)n;
    CHECK(n > ISWS_SAFARI_MAX_URL);
    CHECK(isws_auth_url_matches_callback(&dec, done.url, done.url_len));
    n = isws_encode_auth_done(buf, sizeof(buf), &done);
    CHECK(n > 0 && isws_decode_auth_done(buf, n, &dd) == 0);
    CHECK(dd.url_len == done.url_len && memcmp(dd.url, done.url, dd.url_len) == 0);

    /* Initial URL: 8192 accepted, 8193 rejected by encoder and decoder;
     * SAFARI_OPEN keeps its 2048 bound. */
    CHECK(isws_auth_open_url_valid_ascii("https://a.example/", 18) == 1);
    n = (size_t)snprintf(req.url, sizeof(req.url), "https://accounts.google.com/o/oauth2/v2/auth?x=");
    while (n < ISWS_SAFARI_MAX_URL + 1u) req.url[n++] = 'a';
    CHECK(isws_safari_url_valid_ascii(req.url, n) == 0 && isws_auth_open_url_valid_ascii(req.url, n) == 1);
    while (n < ISWS_AUTH_MAX_URL) req.url[n++] = 'a';
    CHECK(ISWS_AUTH_OPEN_MAX_SIZE <= ISWS_MAX_PAYLOAD);
    req.url[n] = '\0';
    req.url_len = (uint16_t)n;
    n = isws_encode_auth_open(buf, sizeof(buf), &req);
    CHECK(n > 0 && isws_decode_auth_open(buf, n, &dec) == 0);
    CHECK(dec.url_len == ISWS_AUTH_MAX_URL && memcmp(dec.url, req.url, ISWS_AUTH_MAX_URL) == 0);
    req.url_len++; /* url[] holds only ISWS_AUTH_MAX_URL + NUL */
    CHECK(isws_encode_auth_open(buf, sizeof(buf), &req) == 0);
    isws_wr_u16le(buf + 14, req.url_len);
    memmove(buf + ISWS_AUTH_OPEN_MIN_SIZE + req.url_len, buf + ISWS_AUTH_OPEN_MIN_SIZE + req.url_len - 1u,
            req.callback_a_len);
    buf[ISWS_AUTH_OPEN_MIN_SIZE + req.url_len - 1u] = 'a';
    CHECK(isws_decode_auth_open(buf, ISWS_AUTH_OPEN_MIN_SIZE + req.url_len + req.callback_a_len, &dec) != 0);
}

static void test_auth_reddit_case_roundtrip(void) {
    /* Mixed-case registered scheme; Android Auth Tab returns it lowercased. */
    static const char scheme[] = "RedditOAuth";
    static const char want[] =
        "RedditOAuth://oauth2/callback?state=Ab%2Bc-9_Z&code=xYz-1.2~3%3D#_";
    static isws_auth_open_t req, dec;
    static isws_auth_done_t done, dd;
    static uint8_t buf[ISWS_AUTH_OPEN_MAX_SIZE];
    size_t n;

    memset(&req, 0, sizeof(req));
    req.request_id = 9;
    req.callback_type = ISWS_AUTH_CALLBACK_CUSTOM_SCHEME;
    memcpy(req.callback_a, scheme, sizeof(scheme) - 1u);
    req.callback_a_len = (uint16_t)(sizeof(scheme) - 1u);
    n = (size_t)snprintf(req.url, sizeof(req.url), "https://www.reddit.com/api/v1/authorize");
    req.url_len = (uint16_t)n;
    n = isws_encode_auth_open(buf, sizeof(buf), &req);
    CHECK(n > 0 && isws_decode_auth_open(buf, n, &dec) == 0);

    memset(&done, 0, sizeof(done));
    done.request_id = 9;
    done.status = ISWS_AUTH_STATUS_OK;
    n = (size_t)snprintf(done.url, sizeof(done.url), "redditoauth%s", want + 11);
    done.url_len = (uint16_t)n;
    n = isws_encode_auth_done(buf, sizeof(buf), &done);
    CHECK(n > 0 && isws_decode_auth_done(buf, n, &dd) == 0);
    CHECK(isws_auth_url_matches_callback(&dec, dd.url, dd.url_len));
    isws_auth_restore_callback_case(&dec, dd.url, dd.url_len);
    CHECK(dd.url_len == sizeof(want) - 1u && memcmp(dd.url, want, dd.url_len) == 0);
    /* Already exact: untouched. Prefix-only scheme: untouched. */
    isws_auth_restore_callback_case(&dec, dd.url, dd.url_len);
    CHECK(memcmp(dd.url, want, dd.url_len) == 0);
    {
        char other[] = "redditoauthx://a?code=1";
        isws_auth_restore_callback_case(&dec, other, sizeof(other) - 1u);
        CHECK(strcmp(other, "redditoauthx://a?code=1") == 0);
    }

    /* HTTPS callback: host restored, path/query bytes untouched. */
    memset(&req, 0, sizeof(req));
    req.callback_type = ISWS_AUTH_CALLBACK_HTTPS;
    memcpy(req.callback_a, "Auth.Reddit.com", 15);
    req.callback_a_len = 15;
    memcpy(req.callback_b, "/cb", 3);
    req.callback_b_len = 3;
    {
        char u[] = "https://auth.reddit.com/cb?state=S&code=C";
        CHECK(isws_auth_url_matches_callback(&req, u, sizeof(u) - 1u));
        isws_auth_restore_callback_case(&req, u, sizeof(u) - 1u);
        CHECK(strcmp(u, "https://Auth.Reddit.com/cb?state=S&code=C") == 0);
    }
}

static void test_auth(void) {
    uint8_t buf[ISWS_AUTH_OPEN_MAX_SIZE + 32];
    isws_ready_t r = {ISWS_VERSION, ISWS_READY_FLAG_AUTH_TAB, 2};
    isws_ready_t r2 = {0};
    CHECK(ISWS_READY_FLAG_AUTH_TAB == 0x00200000u);
    CHECK((ISWS_READY_FLAG_AUTH_TAB &
           (ISWS_READY_FLAG_HAPTICS | ISWS_READY_HAPTIC_CAPS_MASK | ISWS_READY_FLAG_VISIBILITY |
            ISWS_READY_FLAG_DOCPICKER | ISWS_READY_FLAG_SAFARI | ISWS_READY_FLAG_FILE_EXPORT |
            ISWS_READY_FLAG_SHARE | ISWS_READY_FLAG_PHOTO_PICK | ISWS_READY_FLAG_MEDIA_SAVE)) == 0u);
    CHECK(isws_encode_ready(buf, sizeof(buf), &r) == ISWS_READY_PAYLOAD_SIZE);
    CHECK(isws_decode_ready(buf, ISWS_READY_PAYLOAD_SIZE, &r2) == 0);
    CHECK((r2.flags & ISWS_READY_FLAG_AUTH_TAB) != 0);

    CHECK(isws_auth_scheme_valid_ascii("myapp", 5) == 1);
    CHECK(isws_auth_scheme_valid_ascii("com.example.app-1+auth", 22) == 1);
    CHECK(isws_auth_scheme_valid_ascii("http", 4) == 0);
    CHECK(isws_auth_scheme_valid_ascii("HTTPS", 5) == 0);
    CHECK(isws_auth_scheme_valid_ascii("javascript", 10) == 0);
    CHECK(isws_auth_scheme_valid_ascii("android-app", 11) == 0);
    CHECK(isws_auth_scheme_valid_ascii("1bad", 4) == 0);
    CHECK(isws_auth_scheme_valid_ascii("", 0) == 0);

    CHECK(isws_auth_host_valid_ascii("auth.example.com", 16) == 1);
    CHECK(isws_auth_host_valid_ascii("-bad.example.com", 16) == 0);
    CHECK(isws_auth_host_valid_ascii("bad..example.com", 16) == 0);
    CHECK(isws_auth_host_valid_ascii(".example.com", 12) == 0);

    CHECK(isws_auth_path_valid_ascii("/", 1) == 1);
    CHECK(isws_auth_path_valid_ascii("/oauth/callback", 15) == 1);
    CHECK(isws_auth_path_valid_ascii("oauth/callback", 14) == 0);
    CHECK(isws_auth_path_valid_ascii("/oauth/../evil", 14) == 0);
    CHECK(isws_auth_path_valid_ascii("/oauth/./evil", 13) == 0);
    CHECK(isws_auth_path_valid_ascii("/oauth?q=1", 10) == 0);

    isws_auth_open_t req = {0}, out = {0};
    req.request_id = 77;
    req.flags = ISWS_AUTH_OPEN_FLAG_EPHEMERAL;
    req.callback_type = ISWS_AUTH_CALLBACK_CUSTOM_SCHEME;
    const char *u = "https://idp.example.com/auth?state=123";
    req.url_len = (uint16_t)strlen(u);
    memcpy(req.url, u, req.url_len + 1);
    req.callback_a_len = 5;
    memcpy(req.callback_a, "myapp", 6);
    size_t n = isws_encode_auth_open(buf, sizeof(buf), &req);
    CHECK(n == ISWS_AUTH_OPEN_MIN_SIZE + req.url_len + req.callback_a_len);
    CHECK(isws_decode_auth_open(buf, n, &out) == 0);
    CHECK(out.request_id == 77 && out.flags == ISWS_AUTH_OPEN_FLAG_EPHEMERAL &&
          strcmp(out.url, u) == 0 && strcmp(out.callback_a, "myapp") == 0);
    CHECK(isws_decode_auth_open(buf, n - 1, &out) == -1);
    CHECK(isws_decode_auth_open(buf, n + 1, &out) == -1);
    req.flags = 2u;
    CHECK(isws_encode_auth_open(buf, sizeof(buf), &req) == 0);
    req.flags = 0u;
    req.reserved = 1u;
    CHECK(isws_encode_auth_open(buf, sizeof(buf), &req) == 0);
    req.reserved = 0u;

    isws_auth_done_t d = {0}, dout = {0};
    d.request_id = 77;
    d.status = ISWS_AUTH_STATUS_OK;
    memcpy(d.url, "myapp://done?code=abc", 22);
    d.url_len = 21;
    n = isws_encode_auth_done(buf, sizeof(buf), &d);
    CHECK(n == ISWS_AUTH_DONE_MIN_SIZE + 21);
    CHECK(isws_decode_auth_done(buf, n, &dout) == 0);
    CHECK(dout.request_id == 77 && dout.status == ISWS_AUTH_STATUS_OK &&
          strcmp(dout.url, "myapp://done?code=abc") == 0);
    CHECK(isws_decode_auth_done(buf, n - 1, &dout) == -1);
    d.status = ISWS_AUTH_STATUS_UNAVAILABLE;
    CHECK(isws_encode_auth_done(buf, sizeof(buf), &d) == 0); /* URL forbidden on non-OK */
    d.url_len = 0;
    n = isws_encode_auth_done(buf, sizeof(buf), &d);
    CHECK(n == ISWS_AUTH_DONE_MIN_SIZE && isws_decode_auth_done(buf, n, &dout) == 0 &&
          dout.status == ISWS_AUTH_STATUS_UNAVAILABLE && dout.url_len == 0);

    /* Claude 1.261204.19 Google Sign-In: 73-byte scheme, callback > 2048 B. */
    {
        static const char scheme[] =
            "com.googleusercontent.apps.1062961139910-tjdcpu6g9ocbglsuhqdn3qdlo0d382id";
        static const char pre[] = ":/oauth2redirect/google?state=abc&code=4%2F0AVG7fiQx&scope=email";
        static const char rep[] = "%20https%3A%2F%2Fwww.googleapis.com%2Fauth%2Fuserinfo.email";
        static isws_auth_done_t big, bigout;
        static isws_auth_open_t creq;
        static uint8_t dbuf[ISWS_AUTH_DONE_MAX_SIZE];
        size_t sl = sizeof(scheme) - 1u, ul;
        CHECK(sl == 73u && isws_auth_scheme_valid_ascii(scheme, sl) == 1);
        CHECK(ISWS_AUTH_MAX_URL == 8192u && ISWS_AUTH_DONE_MAX_SIZE <= ISWS_MAX_PAYLOAD &&
              ISWS_AUTH_OPEN_MAX_SIZE <= ISWS_MAX_PAYLOAD);
        memset(&big, 0, sizeof(big));
        memcpy(big.url, scheme, sl);
        memcpy(big.url + sl, pre, sizeof(pre) - 1u);
        ul = sl + sizeof(pre) - 1u;
        while (ul + sizeof(rep) - 1u < 3000u) {
            memcpy(big.url + ul, rep, sizeof(rep) - 1u);
            ul += sizeof(rep) - 1u;
        }
        memcpy(big.url + ul, "&authuser=0&prompt=consent", 26);
        ul += 26u;
        CHECK(ul > ISWS_SAFARI_MAX_URL);
        big.url_len = (uint16_t)ul;
        big.request_id = 5;
        big.status = ISWS_AUTH_STATUS_OK;
        memset(&creq, 0, sizeof(creq));
        creq.callback_type = ISWS_AUTH_CALLBACK_CUSTOM_SCHEME;
        memcpy(creq.callback_a, scheme, sl);
        creq.callback_a_len = (uint16_t)sl;
        CHECK(isws_auth_url_matches_callback(&creq, big.url, ul) == 1);
        n = isws_encode_auth_done(dbuf, sizeof(dbuf), &big);
        CHECK(n == ISWS_AUTH_DONE_MIN_SIZE + ul);
        CHECK(isws_decode_auth_done(dbuf, n, &bigout) == 0 && bigout.url_len == ul &&
              memcmp(bigout.url, big.url, ul) == 0 && bigout.url[ul] == '\0');
        /* Exactly ISWS_AUTH_MAX_URL accepted, one more rejected. */
        memset(big.url + ul, 'a', ISWS_AUTH_MAX_URL - ul);
        big.url[ISWS_AUTH_MAX_URL] = '\0';
        CHECK(isws_auth_callback_url_valid_ascii(big.url, ISWS_AUTH_MAX_URL) == 1);
        CHECK(isws_auth_callback_url_valid_ascii(big.url, ISWS_AUTH_MAX_URL + 1u) == 0);
        /* HTTPS callbacks share the larger bound; initial URL keeps 2048. */
        memcpy(big.url, "https://claude.ai/cb?", 21);
        CHECK(isws_auth_callback_url_valid_ascii(big.url, 4000u) == 1);
        CHECK(isws_safari_url_valid_ascii(big.url, 4000u) == 0);
    }
}

static void test_bridge_bounds(void) {
    static const struct { uint16_t type; uint32_t min, max; } want[] = {
        { 9u, 34u, 3180u }, { 10u, 33u, 17552u }, { 0x0bu, 16u, 16u }, { 0x0cu, 23u, 32886u },
        { 0x8cu, 16u, 16u }, { 0x8du, 16u, 16u }, { 0x8eu, 16u, 832u }, { 0x8fu, 16u, 16u },
    };
    uint32_t lo = 1, hi = 1;
    CHECK(ISWS_MSG_FILE_EXPORT_OPEN == 9u && ISWS_MSG_SHARE_OPEN == 10u);
    CHECK(ISWS_MSG_PHOTO_PICK_OPEN == 11u && ISWS_MSG_MEDIA_SAVE == 12u);
    CHECK(ISWS_MSG_FILE_EXPORT_RESULT == 0x8cu && ISWS_MSG_SHARE_RESULT == 0x8du);
    CHECK(ISWS_MSG_PHOTO_PICK_RESULT == 0x8eu && ISWS_MSG_MEDIA_SAVE_RESULT == 0x8fu);
    CHECK(ISWS_READY_FLAG_FILE_EXPORT == 0x20000u && ISWS_READY_FLAG_SHARE == 0x40000u);
    CHECK(ISWS_READY_FLAG_PHOTO_PICK == 0x80000u && ISWS_READY_FLAG_MEDIA_SAVE == 0x100000u);
    /* No overlap with the haptic caps or the older capability bits. */
    CHECK(((ISWS_READY_FLAG_FILE_EXPORT | ISWS_READY_FLAG_SHARE | ISWS_READY_FLAG_PHOTO_PICK |
            ISWS_READY_FLAG_MEDIA_SAVE) &
           (ISWS_READY_FLAG_HAPTICS | ISWS_READY_HAPTIC_CAPS_MASK | ISWS_READY_FLAG_VISIBILITY |
            ISWS_READY_FLAG_DOCPICKER | ISWS_READY_FLAG_SAFARI)) == 0u);
    for (size_t i = 0; i < sizeof(want) / sizeof(want[0]); i++) {
        CHECK(isws_bridge_payload_bounds(want[i].type, &lo, &hi) == 1);
        CHECK(lo == want[i].min && hi == want[i].max);
        CHECK(isws_payload_len_ok(want[i].type, want[i].min) == 1);
        CHECK(isws_payload_len_ok(want[i].type, want[i].max) == 1);
        CHECK(isws_payload_len_ok(want[i].type, want[i].min - 1u) == 0);
        CHECK(isws_payload_len_ok(want[i].type, want[i].max + 1u) == 0);
    }
    lo = hi = 7;
    CHECK(isws_bridge_payload_bounds(ISWS_MSG_SAFARI_CLOSED, &lo, &hi) == 0 && lo == 7 && hi == 7);
    CHECK(isws_bridge_payload_bounds(13u, NULL, NULL) == 0);
    CHECK(isws_payload_len_ok(ISWS_MSG_TOUCH, ISWS_MAX_PAYLOAD) == 1);
    CHECK(isws_payload_len_ok(ISWS_MSG_TOUCH, ISWS_MAX_PAYLOAD + 1u) == 0);
}

static void test_status_bar(void) {
    uint8_t buf[16];
    isws_status_bar_t m = {ISWS_STATUS_BAR_LIGHT_CONTENT, ISWS_STATUS_BAR_FLAG_HIDDEN}, out;
    CHECK(isws_encode_status_bar(buf, sizeof(buf), &m) == ISWS_STATUS_BAR_PAYLOAD_SIZE);
    CHECK(isws_decode_status_bar(buf, ISWS_STATUS_BAR_PAYLOAD_SIZE, &out) == 0);
    CHECK(out.style == ISWS_STATUS_BAR_LIGHT_CONTENT && out.flags == ISWS_STATUS_BAR_FLAG_HIDDEN);
    CHECK(isws_decode_status_bar(buf, ISWS_STATUS_BAR_PAYLOAD_SIZE - 1, &out) == -1);
    CHECK(isws_encode_status_bar(buf, ISWS_STATUS_BAR_PAYLOAD_SIZE - 1, &m) == 0);
    isws_wr_u32le(buf, 0);
    CHECK(isws_decode_status_bar(buf, ISWS_STATUS_BAR_PAYLOAD_SIZE, &out) == -1);
    isws_wr_u32le(buf, 3);
    CHECK(isws_decode_status_bar(buf, ISWS_STATUS_BAR_PAYLOAD_SIZE, &out) == -1);
    isws_wr_u32le(buf, ISWS_STATUS_BAR_DARK_CONTENT);
    isws_wr_u32le(buf + 4, 2);
    CHECK(isws_decode_status_bar(buf, ISWS_STATUS_BAR_PAYLOAD_SIZE, &out) == -1);
    m.style = 0;
    CHECK(isws_encode_status_bar(buf, sizeof(buf), &m) == 0);
    m = (isws_status_bar_t){ISWS_STATUS_BAR_DARK_CONTENT, 4};
    CHECK(isws_encode_status_bar(buf, sizeof(buf), &m) == 0);
}

int main(void) {
    test_le_helpers();
    test_header();
    test_hello();
    test_present();
    test_simple_messages();
    test_visibility_wire();
    test_visibility_subscription();
    test_visibility_reconciliation();
    test_haptic();
    test_status_bar();
    test_docpicker();
    test_safari();
    test_auth();
    test_auth_google_long_callback();
    test_auth_reddit_case_roundtrip();
    test_bridge_bounds();
    test_mapping();
    test_damage();
    printf("test_protocol: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
