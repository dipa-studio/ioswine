/* tests/host/rt_selftest.c - Host-side selftest for loader runtime */

#include "loader/sys.h"
#include "loader/rt.h"

static void check_memcpy(void) {
    unsigned char src[128], dst[128];
    for (size_t i = 0; i < sizeof src; i++) src[i] = (unsigned char)(i + 1);
    for (size_t n = 0; n <= 96; n++) {
        size_t from = n % 17, to = n % 31;
        memset(dst, 0, sizeof dst);
        if (memcpy(dst + to, src + from, n) != dst + to) die("memcpy return value");
        for (size_t i = 0; i < sizeof dst; i++) {
            unsigned char want = (i >= to && i < to + n) ? src[from + i - to] : 0;
            if (dst[i] != want) die("memcpy length %zu byte %zu", n, i);
        }
    }
}

__attribute__((noreturn)) void loader_main(long *sp) {
    (void)sp;
    check_memcpy();

    ldprintf(1, "rt: hello\n");
    ldprintf(1, "rt: d=%d u=%u x=%x lx=%lx p=%p s=%s c=%c pct=%%\n",
             -42, 42, 0x2a, 0xdeadbeefcafeUL, (void *)0x1234, "abc", 'Z');
    ldprintf(1, "rt: pad=[%04x] [%4d] [%016lx]\n", 0xff, 7, 0x10UL);
    ldprintf(1, "rt: strlen=%zu strcmp=%d memcmp=%d\n",
             strlen("hello"), strcmp("a", "a"), memcmp("abc", "abc", 3));

    sys1(SYS_exit_group, 0);
    for (;;) { }
}
