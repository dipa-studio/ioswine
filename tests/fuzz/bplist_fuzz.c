/* libFuzzer harness for libsystem_kernel/src/bplist.c. bp_parse decodes
 * on-disk preference plists (cfprefsd), MobileGestalt caches (mg.c) and
 * entitlement blobs (csops.c); all are app- or file-controlled.
 * Properties: parse never reads outside the input; arena exhaustion is an
 * error, not a crash; parse -> write -> parse succeeds and yields a tree of
 * the same shape (types, counts, scalar values, string/data bytes). */
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include "bplist.h"

static uint8_t g_arena1[1u << 20], g_arena2[1u << 20], g_out[1u << 20];

static int count_nodes(const bp_value *v, int depth) {
    if (!v || depth > BP_MAX_DEPTH + 1) return 0;
    int n = 1;
    if (v->type == BP_ARRAY || v->type == BP_DICT)
        for (const bp_value *c = v->child; c; c = c->next) n += count_nodes(c, depth + 1);
    return n;
}

static int max_depth(const bp_value *v) {
    int d = 0;
    if (v->type == BP_ARRAY || v->type == BP_DICT)
        for (const bp_value *c = v->child; c; c = c->next) {
            int cd = max_depth(c) + 1;
            if (cd > d) d = cd;
        }
    return d;
}

static void same(const bp_value *a, const bp_value *b) {
    if (a->type != b->type) abort();
    switch (a->type) {
    case BP_BOOL: if (!a->b != !b->b) abort(); break;
    case BP_INT: case BP_DATE: if (a->i != b->i) abort(); break;
    case BP_UINT: if (a->u != b->u) abort(); break;
    case BP_REAL: if (memcmp(&a->d, &b->d, sizeof a->d) && !(a->d != a->d && b->d != b->d)) abort(); break;
    case BP_STRING: case BP_DATA:
        if (a->len != b->len || (a->len && memcmp(a->s, b->s, a->len))) abort();
        break;
    case BP_ARRAY: case BP_DICT: {
        const bp_value *x = a->child, *y = b->child;
        for (; x && y; x = x->next, y = y->next) {
            if (a->type == BP_DICT && strcmp(x->key, y->key)) abort();
            same(x, y);
        }
        if (x || y) abort();
        break;
    }
    }
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size > (1u << 18)) return 0;
    uint8_t *buf = malloc(size ? size : 1);
    memcpy(buf, data, size);
    bp_arena a;
    /* a small arena too, so exhaustion paths are exercised */
    bp_arena_init(&a, g_arena1, (size & 1) ? 4096 : sizeof g_arena1);
    bp_value *root = NULL;
    int rc = bp_parse(buf, (uint32_t)size, &a, &root);
    free(buf); /* parse promises not to keep pointers into the input */
    if (rc != 0) return 0;
    if (!root) abort();
    if (a.len > a.cap) abort();
    int nodes = count_nodes(root, 0);
    if (nodes > BP_WRITE_MAX_OBJECTS || max_depth(root) >= BP_MAX_DEPTH) return 0;
    uint32_t out_len = 0;
    if (bp_write(root, g_out, sizeof g_out, &out_len) != 0) return 0;
    if (out_len > sizeof g_out) abort();
    bp_arena a2;
    bp_arena_init(&a2, g_arena2, sizeof g_arena2);
    bp_value *root2 = NULL;
    if (bp_parse(g_out, out_len, &a2, &root2) != 0) abort();
    same(root, root2);
    return 0;
}
