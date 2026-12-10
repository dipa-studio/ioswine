/* dispatch_dump: SIGQUIT description of a dispatch_sync waiter (23G90 layout).
 * Builds a dispatch_sync_context and a two-queue target chain in memory and
 * checks the context lookup from the thread-event word, the queue chain walk
 * and the dq_state decoding; also that a word outside a context and an
 * unreadable queue are reported safely. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dispatch_dump.h"

#define POISON 0x0000dead00000000ULL

long lsk_copy_bytes(void *dst, const void *src, size_t size) {
    uintptr_t a = (uintptr_t)src;
    if (a >= POISON && a < POISON + 0x100000000ULL) return -14;
    memcpy(dst, src, size);
    return 0;
}

static char out[8192];
static size_t out_len;
static void emit(const char *s, size_t n) {
    if (out_len + n < sizeof(out)) {
        memcpy(out + out_len, s, n);
        out_len += n;
        out[out_len] = 0;
    }
}

static int failures;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)
#define HAS(s) CHECK(strstr(out, s) != NULL)

static void put64(uint8_t *b, size_t off, uint64_t v) { memcpy(b + off, &v, 8); }
static void put32(uint8_t *b, size_t off, uint32_t v) { memcpy(b + off, &v, 4); }

int main(void) {
    _Alignas(16) uint8_t dsc[112] = {0}, q1[96] = {0}, root[96] = {0};
    /* The dump copies up to 48 label bytes at once (fault-safe on device). */
    static char l1[64] = "com.google.gad.storage", l2[64] = "com.apple.root.default-qos";
    uint64_t dscp = (uintptr_t)dsc;
    put64(dsc, 0, 0x41);                  /* dc_flags: SYNC_WAITER */
    put64(dsc, 40, dscp);                 /* dc_ctxt = &dsc */
    put64(dsc, 48, (uint64_t)-4);         /* dc_data = DISPATCH_WLH_ANON */
    put64(dsc, 56, (uintptr_t)q1);        /* dc_other = top queue */
    put32(dsc, 96, 0xffffffffu);          /* dte_value: still waiting */
    put32(dsc, 100, 0x7003);              /* dsc_waiter */
    /* q1: drain-locked by 0x7000, in barrier, enqueued, inner role, width 1 */
    uint64_t st1 = 0x7000ULL | (1ULL << 54) | (1ULL << 38) | (2ULL << 32) | (1ULL << 41);
    put64(q1, 24, (uintptr_t)root);
    put64(q1, 56, st1);
    put64(q1, 64, 4711);
    put64(q1, 72, (uintptr_t)l1);
    put32(q1, 80, 1);
    put64(root, 24, 0);
    put64(root, 56, 0);
    put64(root, 64, 9);
    put64(root, 72, (uintptr_t)l2);
    put32(root, 80, 0xfff);

    uint64_t dte = dscp + 96;
    CHECK(lsk_dispatch_sync_context(dte) == dscp);
    CHECK(lsk_dispatch_sync_context(dte + 8) == 0);
    CHECK(lsk_dispatch_describe(0x598c, dte + 8, emit) == 0 && out_len == 0);

    int lines = lsk_dispatch_describe(0x598c, dte, emit);
    printf("%s", out);
    CHECK(lines == 3);
    HAS("[lsk DSYNC] tid=0x598c waiter=0x7003");
    HAS("wlh=ANON");
    HAS("queue dq=");
    HAS("label=\"com.google.gad.storage\" width=1");
    HAS("owner=0x7000");
    HAS("max-qos=2");
    HAS("ENQUEUED");
    HAS("IN-BARRIER");
    HAS("width-used=1");
    HAS("role=inner");
    HAS("target dq=");
    HAS("label=\"com.apple.root.default-qos\" width=4095 state=0x0 owner=none");

    /* A queue whose target cannot be read is reported, not dereferenced. */
    put64(q1, 24, POISON + 0x40);
    out_len = 0;
    lines = lsk_dispatch_describe(0x598c, dte, emit);
    CHECK(lines == 3);
    HAS("unreadable");

    /* A base workloop with a suspended, uncontended-sync owner. */
    put64(q1, 24, 0);
    put64(q1, 56, 0x2003ULL | (2ULL << 36) | (1ULL << 35) | (1ULL << 58));
    out_len = 0;
    lsk_dispatch_describe(1, dte, emit);
    HAS("owner=0x2000 uncontended-sync");
    HAS("received-sync-wait role=base-wlh");
    HAS("suspend=1");

    if (failures) {
        printf("dispatch_dump_test: %d failures\n", failures);
        return 1;
    }
    puts("dispatch_dump_test: PASS (context lookup, queue chain, dq_state decode, unreadable target)");
    return 0;
}
