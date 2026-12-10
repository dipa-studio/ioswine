/* Independent 23G90 Foundation invocation and keyed reply layout for testing the svchost guard. */
#include "nsxpc.c"

static void check_native_mg_codec(void) {
    static const char sig[] = "v16@?0@\"NSDictionary\"8";
    static const uint8_t input[] = "bplist17\xa0\x68\0\0\0\0\0\0\0"
        "\x7f\x11\x22" "getServerAnswerForQuestion:reply:\0"
        "\x7f\x11\x0f" "v32@0:8@16@?24\0" "\xa0\x68\0\0\0\0\0\0\0"
        "\x6b" "P\0r\0o\0d\0u\0c\0t\0T\0y\0p\0e\0\xe0";
    static const uint8_t expected[] = "bplist17\xa0\x9c\0\0\0\0\0\0\0\xe0"
        "\x7f\x11\x17" "v16@?0@\"NSDictionary\"8\0" "\xa0\x9c\0\0\0\0\0\0\0"
        "\xd0\x9c\0\0\0\0\0\0\0\x77" "$class\0\x7d" "NSDictionary\0\x78" "NS.keys\0"
        "\xa0\x72\0\0\0\0\0\0\0\x66" "a\0n\0s\0w\0e\0r\0\x7b" "NS.objects\0"
        "\xa0\x9c\0\0\0\0\0\0\0\x6a" "i\0P\0h\0o\0n\0e\x00" "1\x00" "7\0,\x00" "3\0";
    uint8_t body[512], reply[256];
    xw_builder b;
    xw_reader rd;
    nsxpc_request_t request;
    CHECK_RC(xw_builder_init(&b, body, sizeof(body)));
    CHECK_RC(xw_dict_begin(&b));
    CHECK_RC(xw_dict_add_string(&b, "replysig", sig));
    CHECK_RC(xw_dict_add_data(&b, "root", input, sizeof(input) - 1));
    CHECK_RC(xw_dict_end(&b));
    CHECK_RC(xw_reader_init(&rd, body, xw_builder_len(&b), NULL, 0));
    CHECK_RC(nsxpc_parse_request(&rd, &request));
    CHECK(!strcmp(request.selector, "getServerAnswerForQuestion:reply:") && request.has_question &&
          !strcmp(request.question, "ProductType") && request.replysig && !strcmp(request.replysig, sig));
    uint32_t n = 0;
    mg_answer_t answer = {.kind = MG_ANS_STRING, .s = "iPhone17,3"};
    CHECK_RC(nsxpc_encode_reply(sig, &answer, reply, sizeof(reply), &n));
    CHECK(n == sizeof(expected) - 1 && !memcmp(reply, expected, n));
    CHECK(nsxpc_encode_reply(sig, &answer, reply, sizeof(expected) - 2, &n) == XW_ERR_NOSPACE);
}
