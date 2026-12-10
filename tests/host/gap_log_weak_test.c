/* gap_log_weak_test.c: a translation unit that uses gap_log.h without
 * linking gap_log.c (as most host tests that compile a subset of
 * libsystem_kernel/src do) must link and treat every call as a no-op.
 *   cc -std=gnu11 -Wall -Wextra -Werror -iquote libsystem_kernel/src tests/host/gap_log_weak_test.c */
#include "gap_log.h"
#include <stdio.h>

int main(void) {
    iosw_gap("stub", "_weak", "detail", IOSW_GAP_CALLER());
    iosw_gap_exit_flush();
    if (IOSW_GAP_LINKED(iosw_gap_emit)) {
        printf("gap_log_weak_test: iosw_gap_emit unexpectedly resolved\n");
        return 1;
    }
    printf("gap_log_weak_test: 1 checks passed\n");
    return 0;
}
