/*
 * tests/host/bplist_date_test.c - bplist date objects outside the int64
 * nanosecond range (NaN, infinities, huge values) are rejected instead of
 * reaching an undefined double -> int64_t conversion. Includes the fuzzer
 * reproducer tests/fuzz/crashes/bplist-nan-date.bin (review-fuzz).
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "bplist.h"

static int failures;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

static uint8_t g_arena_buf[1 << 16];

/* bplist00 with one date object: header, 0x33 + big-endian double, a one-entry
 * offset table and the 32-byte trailer. */
static uint32_t make_date_plist(uint8_t out[64], double secs) {
    uint64_t bits;
    memcpy(&bits, &secs, 8);
    memcpy(out, "bplist00", 8);
    out[8] = 0x33;
    for (int i = 0; i < 8; i++) out[9 + i] = (uint8_t)(bits >> (56 - 8 * i));
    out[17] = 8; /* offset table */
    uint8_t *t = out + 18;
    memset(t, 0, 32);
    t[6] = 1; /* offset int size */
    t[7] = 1; /* object ref size */
    t[15] = 1; /* num objects */
    t[31] = 17; /* offset table offset */
    return 50;
}

static int parse(const uint8_t *buf, uint32_t len, bp_value **root) {
    bp_arena a;
    bp_arena_init(&a, g_arena_buf, sizeof(g_arena_buf));
    *root = NULL;
    return bp_parse(buf, len, &a, root);
}

int main(void) {
    uint8_t pl[64];
    bp_value *root;

    CHECK(parse(pl, make_date_plist(pl, 0.0), &root) == 0);
    CHECK(root && root->type == BP_DATE && root->i == 978307200LL * 1000000000LL);

    const double bad[] = { NAN, -NAN, INFINITY, -INFINITY, 1e300, -1e300 };
    for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        CHECK(parse(pl, make_date_plist(pl, bad[i]), &root) == XW_ERR_BAD_TYPE);
        CHECK(root == NULL);
    }

    FILE *f = fopen("tests/fuzz/crashes/bplist-nan-date.bin", "rb");
    CHECK(f != NULL);
    if (f) {
        static uint8_t repro[1 << 16];
        size_t n = fread(repro, 1, sizeof(repro), f);
        fclose(f);
        CHECK(n > 0);
        /* The reproducer's NaN date must fail the parse, not convert. */
        CHECK(parse(repro, (uint32_t)n, &root) != 0);
    }

    if (failures) {
        printf("FAIL bplist_date_test: %d failures\n", failures);
        return 1;
    }
    printf("PASS bplist_date_test\n");
    return 0;
}
