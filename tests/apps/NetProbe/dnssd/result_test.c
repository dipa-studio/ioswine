#include "result_state.h"
#include <assert.h>
#include <stdio.h>

int main(void) {
    struct query q = {0};
    assert(!send_record(&q) && !stop_query(&q, 0) && !retire_active_query(&q));
    assert(start_query(&q,78) && !start_query(&q,78) && !start_query(&q,79));
    assert(!stop_query(&q,79) && send_record(&q) && !send_record(&q));
    assert(stop_query(&q,78) && !stop_query(&q,78));
    assert(!send_record(&q) && !start_query(&q,78));
    struct query cancelled = {0};
    assert(start_query(&cancelled,78) && stop_query(&cancelled,78));
    assert(!send_record(&cancelled) && !start_query(&cancelled,79));
    struct query late_barrier = {0};
    assert(start_query(&late_barrier, UINT64_MAX));
    assert(retire_active_query(&late_barrier) && !send_record(&late_barrier));
    assert(!retire_active_query(&late_barrier) && !start_query(&late_barrier, 0));

    struct query expired_after_send = {0};
    assert(start_query(&expired_after_send, 0) && send_record(&expired_after_send));
    assert(retire_active_query(&expired_after_send));
    assert(!stop_query(&expired_after_send, 0) && !send_record(&expired_after_send));
    puts("PASS: pre-ACK, duplicate start, mismatched ID, one address, stop-before-send, expiry before/after send, late barrier");
}
