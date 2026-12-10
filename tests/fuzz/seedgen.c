/* Seed generator for the xpcwire/bplist fuzzers: writes valid messages
 * built with the production encoders into <dir>/xpcwire and <dir>/bplist. */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include "xpcwire.h"
#include "bplist.h"

static void save(const char *dir, const char *name, uint8_t mode, uint8_t nd,
                 const uint8_t *p, uint32_t n) {
    char path[512];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    FILE *f = fopen(path, "wb");
    if (!f) { perror(path); exit(1); }
    if (mode != 0xff) { fputc(mode, f); fputc(nd, f); }
    fwrite(p, 1, n, f);
    fclose(f);
}

int main(int argc, char **argv) {
    if (argc < 3) { fprintf(stderr, "usage: %s <xpcwire-dir> <bplist-dir>\n", argv[0]); return 2; }
    static uint8_t buf[8192];
    xw_builder b;
    uint8_t uuid[16] = {1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16};

    /* 1: flat dict with every scalar type */
    xw_builder_init(&b, buf, sizeof buf);
    xw_dict_begin(&b);
    xw_dict_add_null(&b, "n"); xw_dict_add_bool(&b, "b", 1);
    xw_dict_add_int64(&b, "i", -5); xw_dict_add_uint64(&b, "u", 7);
    xw_dict_add_double(&b, "d", 1.5); xw_dict_add_string(&b, "s", "hello");
    xw_dict_add_data(&b, "data", "abcdefg", 7); xw_dict_add_uuid(&b, "uuid", uuid);
    xw_dict_add_date(&b, "date", 123456789);
    xw_dict_add_mach_send(&b, "port", 0x1000, XW_MSG_TYPE_MOVE_SEND);
    xw_dict_add_fd(&b, "fd", 0x1001, XW_MSG_TYPE_MOVE_SEND);
    xw_dict_end(&b);
    if (!xw_builder_error(&b)) for (int m = 0; m < 4; m++) {
        char nm[32]; snprintf(nm, sizeof nm, "scalars-%d", m);
        save(argv[1], nm, (uint8_t)m, 2, buf, xw_builder_len(&b));
    }

    /* 2: nested bsxpc-shaped message */
    xw_builder_init(&b, buf, sizeof buf);
    xw_dict_begin(&b);
    xw_dict_add_string(&b, "bsxpc", "message");
    xw_dict_add_string(&b, "bsxpc_SEL", "activateWithContext:");
    xw_dict_add_uint64(&b, "bsxpc_CID", 42); xw_dict_add_bool(&b, "bsxpc_CIDr", 0);
    xw_dict_add_dict_begin(&b, "bsxpc_context");
    xw_dict_add_array_begin(&b, "arr");
    xw_add_int64(&b, 1); xw_add_string(&b, "x"); xw_array_begin(&b); xw_add_null(&b); xw_array_end(&b);
    xw_array_end(&b);
    xw_dict_add_data_ool(&b, "ool", 64, 0x2000, XW_MSG_TYPE_COPY_SEND);
    xw_dict_end(&b);
    xw_dict_end(&b);
    if (!xw_builder_error(&b)) for (int m = 0; m < 4; m++) {
        char nm[32]; snprintf(nm, sizeof nm, "bsxpc-%d", m);
        save(argv[1], nm, (uint8_t)m, 1, buf, xw_builder_len(&b));
    }

    /* 3: NSXPC-shaped request (bplist17 root) */
    static const uint8_t nsroot[] = "bplist17\xa0\x70" "doSomething:\x00\x50" "question\x00\xe0\xe0\xe0";
    xw_builder_init(&b, buf, sizeof buf);
    xw_dict_begin(&b);
    xw_dict_add_uint64(&b, "proxynum", 1); xw_dict_add_uint64(&b, "sequence", 3);
    xw_dict_add_uint64(&b, "f", 0x1); xw_dict_add_string(&b, "replysig", "v@?@");
    xw_dict_add_data(&b, "root", nsroot, sizeof nsroot - 1);
    xw_dict_end(&b);
    if (!xw_builder_error(&b)) save(argv[1], "nsxpc-3", 3, 0, buf, xw_builder_len(&b));

    /* 4: envelope (mode 1): complex Mach message with one port descriptor */
    xw_builder_init(&b, buf + 64, sizeof buf - 64);
    xw_dict_begin(&b); xw_dict_add_string(&b, "k", "v"); xw_dict_end(&b);
    uint32_t body = xw_builder_len(&b);
    uint32_t hdr[10] = {0};
    hdr[0] = XW_MSGH_BITS_COMPLEX | 0x1513;
    hdr[2] = 0x103; hdr[3] = 0x203; hdr[5] = XW_MSGH_ID_XPC;
    hdr[6] = 1;                     /* descriptor count */
    hdr[7] = 0x303; hdr[8] = 0;     /* port descriptor: name, pad */
    hdr[9] = (uint32_t)(XW_MSG_TYPE_MOVE_SEND << 16) | (XW_DESC_PORT << 24);
    hdr[1] = 40 + body;
    static uint8_t env[8192];
    memcpy(env, hdr, 40); memmove(env + 40, buf + 64, body);
    save(argv[1], "envelope-1", 1, 0, env, 40 + body);

    /* bplist seeds via bp_write */
    static uint8_t arena[65536], out[65536];
    bp_arena a; bp_arena_init(&a, arena, sizeof arena);
    bp_value *root = bp_new(&a, BP_DICT);
    bp_dict_set(&a, root, "str", bp_new_string(&a, "value"));
    bp_dict_set(&a, root, "int", bp_new_int(&a, -77));
    bp_dict_set(&a, root, "big", bp_new_uint(&a, 0xffffffffffffull));
    bp_dict_set(&a, root, "t", bp_new_bool(&a, 1));
    bp_dict_set(&a, root, "r", bp_new_real(&a, 3.25));
    bp_dict_set(&a, root, "d", bp_new_data(&a, "\x00\x01\x02", 3));
    bp_value *arr = bp_new(&a, BP_ARRAY);
    bp_array_append(&a, arr, bp_new_string(&a, "\xc3\xa9t\xc3\xa9 unicode"));
    bp_array_append(&a, arr, bp_new_int(&a, 1));
    bp_dict_set(&a, root, "arr", arr);
    uint32_t ol = 0;
    if (bp_write(root, out, sizeof out, &ol) == 0) save(argv[2], "dict", 0xff, 0, out, ol);
    return 0;
}
