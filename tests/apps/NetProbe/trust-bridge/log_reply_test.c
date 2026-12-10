/* Host test for trust_bridge_log_reply() allowlisted check-key logging.
 * Verifies:
 *   1. Trusted replies (result=1, result=4) emit nothing.
 *   2. Non-trusted replies without details keep exact "[trust-bridge] op=8 result=5\n".
 *   3. Non-trusted replies with details append ONLY allowlisted static Apple check-key
 *      names (deduplicated) and strictly omit hostnames, certs, tokens, or unknown keys.
 *   4. Non-trusted replies with only non-allowlisted details keys emit no " checks=" suffix.
 *   5. Error replies keep exact "[trust-bridge] op=8 error=-4\n".
 *   6. Non-dict elements in details are safely skipped.
 */
#define _GNU_SOURCE
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "trust_bridge.h"
#include "svchost.h"

extern void trust_bridge_log_reply(const struct trust_bridge_frame *f);

/* Minimal stubs for unused symbols in trust_bridge.c */
mach_port_name_t svchost_lookup_port(const char *name) { (void)name; return 0; }
int svchost_register(const char *name, svchost_handler_t handler, void *ctx, mach_port_name_t *out_port) {
    (void)name; (void)handler; (void)ctx; (void)out_port;
    return 0;
}
void trust_bridge_worker(void) {}
void trust_bridge_proxy(void) {}

static void capture_log_reply(const struct trust_bridge_frame *f, char *out, size_t cap) {
    int pfd[2];
    assert(pipe(pfd) == 0);
    int saved = dup(2);
    assert(saved >= 0);
    assert(dup2(pfd[1], 2) == 2);
    close(pfd[1]);

    trust_bridge_log_reply(f);

    assert(dup2(saved, 2) == 2);
    close(saved);

    size_t total = 0;
    ssize_t r;
    while (total + 1 < cap && (r = read(pfd[0], out + total, cap - 1 - total)) > 0) {
        total += (size_t)r;
    }
    close(pfd[0]);
    out[total] = '\0';
}

static void init_reply_frame(struct trust_bridge_frame *f, const xw_builder *b) {
    f->id = 1;
    f->msgid = XW_MSGH_ID_XPC_REPLY;
    f->ool = 0;
    f->count = b->ndescs;
    f->cpx = b->len;
    f->total = b->len;
    assert(trust_bridge_inspect(f, 0));
}

int main(void) {
    struct trust_bridge_frame *f = calloc(1, sizeof(*f));
    assert(f != NULL);
    xw_builder b;
    char out[512];

    /* 1. Trusted replies (result=1 and result=4) must emit nothing, even with details. */
    for (int64_t ok_res = 1; ok_res <= 4; ok_res += 3) {
        assert(!xw_builder_init(&b, f->bytes, TRUST_BRIDGE_MAX));
        assert(!xw_dict_begin(&b));
        assert(!xw_dict_add_int64(&b, "result", ok_res));
        assert(!xw_dict_add_array_begin(&b, "details"));
        assert(!xw_dict_begin(&b));
        assert(!xw_dict_add_bool(&b, "AnchorTrusted", 1));
        assert(!xw_dict_end(&b));
        assert(!xw_array_end(&b));
        assert(!xw_dict_end(&b));
        init_reply_frame(f, &b);
        capture_log_reply(f, out, sizeof(out));
        assert(out[0] == '\0');
    }

    /* 2. Non-trusted reply (result=5) without details keeps exact legacy prefix. */
    assert(!xw_builder_init(&b, f->bytes, TRUST_BRIDGE_MAX));
    assert(!xw_dict_begin(&b));
    assert(!xw_dict_add_int64(&b, "result", 5));
    assert(!xw_dict_end(&b));
    init_reply_frame(f, &b);
    capture_log_reply(f, out, sizeof(out));
    assert(strcmp(out, "[trust-bridge] op=8 result=5\n") == 0);

    /* 3. Non-trusted reply with mixed allowlisted + secret/arbitrary keys. */
    assert(!xw_builder_init(&b, f->bytes, TRUST_BRIDGE_MAX));
    assert(!xw_dict_begin(&b));
    assert(!xw_dict_add_int64(&b, "result", 5));
    assert(!xw_dict_add_array_begin(&b, "details"));
    /* Cert 0: allowlisted + secret/arbitrary keys */
    assert(!xw_dict_begin(&b));
    assert(!xw_dict_add_bool(&b, "AnchorTrusted", 0));
    assert(!xw_dict_add_string(&b, "secret.example.com", "super-secret-token"));
    assert(!xw_dict_add_bool(&b, "HostName", 0));
    assert(!xw_dict_add_string(&b, "LeafCertDER", "MIID-SECRET-CERT"));
    assert(!xw_dict_end(&b));
    /* Cert 1: duplicate AnchorTrusted + new allowlisted + arbitrary key */
    assert(!xw_dict_begin(&b));
    assert(!xw_dict_add_bool(&b, "AnchorTrusted", 0));
    assert(!xw_dict_add_bool(&b, "ValidityPeriodMaximums", 0));
    assert(!xw_dict_add_int64(&b, "ArbitraryKey", 42));
    assert(!xw_dict_end(&b));
    assert(!xw_array_end(&b));
    assert(!xw_dict_end(&b));
    init_reply_frame(f, &b);
    capture_log_reply(f, out, sizeof(out));
    assert(strcmp(out, "[trust-bridge] op=8 result=5 checks=AnchorTrusted,HostName,ValidityPeriodMaximums\n") == 0);
    assert(strstr(out, "secret.example.com") == NULL);
    assert(strstr(out, "super-secret-token") == NULL);
    assert(strstr(out, "LeafCertDER") == NULL);
    assert(strstr(out, "MIID") == NULL);
    assert(strstr(out, "ArbitraryKey") == NULL);

    /* 4. Non-trusted reply with ONLY non-allowlisted keys omits checks= completely. */
    assert(!xw_builder_init(&b, f->bytes, TRUST_BRIDGE_MAX));
    assert(!xw_dict_begin(&b));
    assert(!xw_dict_add_int64(&b, "result", 5));
    assert(!xw_dict_add_array_begin(&b, "details"));
    assert(!xw_dict_begin(&b));
    assert(!xw_dict_add_string(&b, "CustomHost", "private.internal"));
    assert(!xw_dict_add_string(&b, "OAuthToken", "tok_12345"));
    assert(!xw_dict_end(&b));
    assert(!xw_array_end(&b));
    assert(!xw_dict_end(&b));
    init_reply_frame(f, &b);
    capture_log_reply(f, out, sizeof(out));
    assert(strcmp(out, "[trust-bridge] op=8 result=5\n") == 0);

    /* 5. Error reply keeps exact "[trust-bridge] op=8 error=-4\n". */
    trust_bridge_error(f);
    capture_log_reply(f, out, sizeof(out));
    assert(strcmp(out, "[trust-bridge] op=8 error=-4\n") == 0);

    /* 6. Non-dict element in details is safely skipped; subsequent dict is parsed. */
    assert(!xw_builder_init(&b, f->bytes, TRUST_BRIDGE_MAX));
    assert(!xw_dict_begin(&b));
    assert(!xw_dict_add_int64(&b, "result", 6));
    assert(!xw_dict_add_array_begin(&b, "details"));
    assert(!xw_add_string(&b, "not-a-dict-secret"));
    assert(!xw_dict_begin(&b));
    assert(!xw_dict_add_bool(&b, "Revocation", 0));
    assert(!xw_dict_end(&b));
    assert(!xw_array_end(&b));
    assert(!xw_dict_end(&b));
    init_reply_frame(f, &b);
    capture_log_reply(f, out, sizeof(out));
    assert(strcmp(out, "[trust-bridge] op=8 result=6 checks=Revocation\n") == 0);

    free(f);
    printf("trust-bridge log_reply_test: all checks passed\n");
    return 0;
}
