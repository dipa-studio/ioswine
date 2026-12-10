#pragma once
#include <stdint.h>

/* One admitted libxpc peer and one query per private process. All calls are
 * on its serial queue. Retiring an ID is permanent, even after a stop. */
enum phase { UNUSED, ACKED, SENT, RETIRED };
struct query { enum phase phase; uint64_t id; };
static inline int start_query(struct query *q, uint64_t id) {
    if (q->phase != UNUSED) return 0;
    q->id = id;
    q->phase = ACKED;
    return 1;
}
static inline int send_record(struct query *q) {
    if (q->phase != ACKED) return 0;
    q->phase = SENT;
    return 1;
}
static inline int retire_active_query(struct query *q) {
    if (q->phase != ACKED && q->phase != SENT) return 0;
    q->phase = RETIRED;
    return 1;
}
static inline int stop_query(struct query *q, uint64_t id) {
    return q->id == id && retire_active_query(q);
}
