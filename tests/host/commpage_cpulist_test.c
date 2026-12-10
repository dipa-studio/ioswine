/* loader/cpulist.h: sysfs CPU list parsing used to size the commpage. */
#include <stdio.h>
#include <string.h>
#include "../../loader/cpulist.h"

static int fails;
static void check(const char *s, int want, unsigned long w0) {
    unsigned long m[2] = {0, 0};
    int got = cpulist_parse(s, strlen(s), m, 2);
    if (got != want || (want >= 0 && m[0] != w0)) {
        printf("FAIL '%s': got %d mask %lx want %d %lx\n", s, got, m[0], want, w0);
        fails++;
    }
}

int main(void) {
    check("0-7\n", 8, 0xff);        /* SD 8 Gen 1: 4xA510 + 3xA710 + X2 */
    check("0-3\n", 4, 0xf);
    check("0", 1, 1);
    check("0-3,5,7\n", 6, 0xaf);
    check("4-7,0-5", 8, 0xff);
    check("", 0, 0);
    check("3-1", -1, 0);
    check("0-", -1, 0);
    check("a", -1, 0);
    check("0,", -1, 0);
    check("0 1", -1, 0);
    check("99999", -1, 0);
    {
        unsigned long m[1] = {0};
        int got = cpulist_parse("0-200", 5, m, 1);
        if (got != 64 || m[0] != ~0UL) { printf("FAIL clamp %d\n", got); fails++; }
    }
    printf("%s\n", fails ? "FAIL" : "PASS");
    return fails != 0;
}
