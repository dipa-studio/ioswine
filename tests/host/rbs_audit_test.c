/* rbs_audit_fill_self: only an all-zero token of our own handle is filled. */
#define RBS_AUDIT_HOST_TEST 1
#include <stdio.h>
#include <string.h>
#include "rbs_audit.h"

static int failures, checks;
#define CHECK(c) do { ++checks; if (!(c)) { ++failures; printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)

int main(void) {
    rbs_audit_token t = {{0}};
    CHECK(rbs_audit_fill_self(&t, 4242, 4242, 501, 502, 20, 21) == 1);
    CHECK(t.val[0] == 501 && t.val[1] == 502 && t.val[2] == 21 && t.val[3] == 501 && t.val[4] == 20);
    CHECK(t.val[5] == 4242 && t.val[6] == 0 && t.val[7] == 1);

    rbs_audit_token real = {{1, 2, 3, 4, 5, 77, 0, 9}};
    rbs_audit_token copy = real;
    CHECK(rbs_audit_fill_self(&copy, 77, 77, 0, 0, 0, 0) == 0);
    CHECK(memcmp(&copy, &real, sizeof real) == 0);

    rbs_audit_token other = {{0}};
    CHECK(rbs_audit_fill_self(&other, 4243, 4242, 0, 0, 0, 0) == 0);
    CHECK(other.val[5] == 0);
    CHECK(rbs_audit_fill_self(&other, 0, 0, 0, 0, 0, 0) == 0);
    CHECK(rbs_audit_fill_self(&other, -1, -1, 0, 0, 0, 0) == 0);

    printf("rbs_audit_test: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}
