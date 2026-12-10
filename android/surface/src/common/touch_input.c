/*
 * touch_input.c - Presenter-side motion-event to ISWS TOUCH mapper.
 *
 * Implements touch_input.h. Pure C11, no platform calls, no malloc.
 * See the header for the rules; the audit findings are in PLAN.md
 * (F2, F3, F4, F5, F13).
 */
#include "touch_input.h"

static int ti_map_equal(const isws_info_t *a, const isws_info_t *b) {
    if (a->screen_w != b->screen_w) return 0;
    if (a->screen_h != b->screen_h) return 0;
    if (a->client_w != b->client_w) return 0;
    if (a->client_h != b->client_h) return 0;
    if (a->scale != b->scale) return 0;
    if (a->offset_x != b->offset_x) return 0;
    if (a->offset_y != b->offset_y) return 0;
    if (a->rotation != b->rotation) return 0;
    return 1;
}

static uint32_t ti_active_count(const ti_mapper_t *m) {
    uint32_t n = 0;
    uint32_t i;
    for (i = 0; i < ISWS_MAX_POINTERS; i++) {
        if (m->slot_active[i]) n++;
    }
    return n;
}

static int ti_find_slot(const ti_mapper_t *m, uint32_t android_id) {
    uint32_t i;
    for (i = 0; i < ISWS_MAX_POINTERS; i++) {
        if (m->slot_active[i] && m->slot_android_id[i] == android_id) {
            return (int)i;
        }
    }
    return -1;
}

static int ti_alloc_slot(ti_mapper_t *m, uint32_t android_id) {
    uint32_t i;
    for (i = 0; i < ISWS_MAX_POINTERS; i++) {
        if (!m->slot_active[i]) {
            m->slot_active[i] = 1;
            m->slot_android_id[i] = android_id;
            m->slot_last_x[i] = 0.0f;
            m->slot_last_y[i] = 0.0f;
            return (int)i;
        }
    }
    return -1;
}

static int ti_is_canceled(const ti_mapper_t *m, uint32_t android_id) {
    uint32_t i;
    for (i = 0; i < TI_MAX_CANCELED; i++) {
        if (m->canceled_active[i] && m->canceled_android_id[i] == android_id) {
            return 1;
        }
    }
    return 0;
}

static void ti_mark_canceled(ti_mapper_t *m, uint32_t android_id) {
    uint32_t i;
    if (ti_is_canceled(m, android_id)) return;
    for (i = 0; i < TI_MAX_CANCELED; i++) {
        if (!m->canceled_active[i]) {
            m->canceled_active[i] = 1;
            m->canceled_android_id[i] = android_id;
            return;
        }
    }
    i = m->canceled_next % TI_MAX_CANCELED;
    m->canceled_next = (i + 1u) % TI_MAX_CANCELED;
    m->canceled_active[i] = 1;
    m->canceled_android_id[i] = android_id;
}

static void ti_clear_canceled(ti_mapper_t *m, uint32_t android_id) {
    uint32_t i;
    for (i = 0; i < TI_MAX_CANCELED; i++) {
        if (m->canceled_active[i] && m->canceled_android_id[i] == android_id) {
            m->canceled_active[i] = 0;
            m->canceled_android_id[i] = 0;
        }
    }
}

static void ti_clear_all_canceled(ti_mapper_t *m) {
    uint32_t i;
    for (i = 0; i < TI_MAX_CANCELED; i++) {
        m->canceled_active[i] = 0;
        m->canceled_android_id[i] = 0;
    }
    m->canceled_next = 0;
}

enum { TI_EDGE_NONE, TI_EDGE_LEFT, TI_EDGE_RIGHT, TI_EDGE_TOP, TI_EDGE_BOTTOM };

static void ti_bar_clear(ti_mapper_t *m, uint32_t android_id) {
    uint32_t i;
    for (i = 0; i < ISWS_MAX_POINTERS; i++) {
        if (m->bar_edge[i] && m->bar_android_id[i] == android_id) m->bar_edge[i] = TI_EDGE_NONE;
    }
}

static void ti_bar_clear_all(ti_mapper_t *m) {
    uint32_t i;
    for (i = 0; i < ISWS_MAX_POINTERS; i++) {
        m->bar_edge[i] = TI_EDGE_NONE;
        m->bar_android_id[i] = 0;
    }
}

/* Remember which bar a dropped DOWN landed in. */
static void ti_bar_note(ti_mapper_t *m, uint32_t android_id, float sx, float sy) {
    int32_t x0, y0, x1, y1;
    uint8_t edge = TI_EDGE_NONE;
    uint32_t i;
    isws_dest_rect(&m->map, &x0, &y0, &x1, &y1);
    if (sx < (float)x0) edge = TI_EDGE_LEFT;
    else if (sx >= (float)x1) edge = TI_EDGE_RIGHT;
    else if (sy < (float)y0) edge = TI_EDGE_TOP;
    else if (sy >= (float)y1) edge = TI_EDGE_BOTTOM;
    ti_bar_clear(m, android_id);
    if (edge == TI_EDGE_NONE) return;
    for (i = 0; i < ISWS_MAX_POINTERS; i++) {
        if (!m->bar_edge[i]) {
            m->bar_android_id[i] = android_id;
            m->bar_edge[i] = edge;
            return;
        }
    }
}

/* A contact that began in a bar enters at the frame edge it crossed. */
static void ti_bar_enter(ti_mapper_t *m, uint32_t android_id, float *cx, float *cy) {
    uint32_t i;
    for (i = 0; i < ISWS_MAX_POINTERS; i++) {
        if (!m->bar_edge[i] || m->bar_android_id[i] != android_id) continue;
        switch (m->bar_edge[i]) {
            case TI_EDGE_LEFT: *cx = 0.0f; break;
            case TI_EDGE_RIGHT: *cx = (float)m->map.client_w - 1.0f; break;
            case TI_EDGE_TOP: *cy = 0.0f; break;
            case TI_EDGE_BOTTOM: *cy = (float)m->map.client_h - 1.0f; break;
            default: break;
        }
        m->bar_edge[i] = TI_EDGE_NONE;
        return;
    }
}

static void ti_emit_one(ti_mapper_t *m, ti_emit_fn emit, void *emit_ctx,
                        uint32_t action, uint32_t slot, uint32_t count,
                        float cx, float cy, int64_t ts) {
    isws_touch_t t;
    t.action = action;
    t.pointer_id = slot;
    t.pointer_count = count;
    t.x = cx;
    t.y = cy;
    t.timestamp_ns = ts;
    emit(emit_ctx, &t);
    m->stats.emitted++;
    m->slot_last_x[slot] = cx;
    m->slot_last_y[slot] = cy;
}

/* Emit CANCEL for every active contact, in slot order, then clear the
 * table. The count in each message is the number of contacts still
 * down including the one being cancelled, matching the wire rule. */
static void ti_cancel_all(ti_mapper_t *m, ti_emit_fn emit, void *emit_ctx,
                          int64_t ts) {
    uint32_t i;
    uint32_t remaining = ti_active_count(m);
    for (i = 0; i < ISWS_MAX_POINTERS; i++) {
        if (!m->slot_active[i]) continue;
        ti_emit_one(m, emit, emit_ctx, ISWS_TOUCH_CANCEL, i, remaining,
                    m->slot_last_x[i], m->slot_last_y[i], ts);
        m->stats.cancel_all_sent++;
        m->slot_active[i] = 0;
        m->slot_android_id[i] = 0;
        if (remaining > 0) remaining--;
    }
}

void ti_mapper_init(ti_mapper_t *m) {
    uint32_t i;
    if (!m) return;
    m->map.screen_w = 0;
    m->map.screen_h = 0;
    m->map.client_w = 0;
    m->map.client_h = 0;
    m->map.scale = 0.0f;
    m->map.offset_x = 0.0f;
    m->map.offset_y = 0.0f;
    m->map.rotation = 0;
    m->map_set = 0;
    for (i = 0; i < ISWS_MAX_POINTERS; i++) {
        m->slot_android_id[i] = 0;
        m->slot_active[i] = 0;
        m->slot_last_x[i] = 0.0f;
        m->slot_last_y[i] = 0.0f;
    }
    ti_clear_all_canceled(m);
    ti_bar_clear_all(m);
    m->stats.emitted = 0;
    m->stats.dropped_down_outside = 0;
    m->stats.dropped_no_slot = 0;
    m->stats.dropped_unknown_up = 0;
    m->stats.dropped_dup_move = 0;
    m->stats.ignored_actions = 0;
    m->stats.cancel_all_sent = 0;
    m->stats.dropped_canceled_move = 0;
}

void ti_mapper_set_map(ti_mapper_t *m, const isws_info_t *map,
                       ti_emit_fn emit, void *emit_ctx) {
    if (!m || !map) return;
    if (m->map_set && ti_map_equal(&m->map, map)) return;
    if (m->map_set && ti_active_count(m) > 0) {
        /* Geometry changed under live contacts: cancel them first so
         * the client does not keep a finger down at stale coords, and
         * remember their Android pointer IDs so subsequent MOVEs while
         * still held do not synthesize a ghost DOWN on another button.
         * The timestamp here is 0; the client treats 0 as unknown and
         * does not apply its stale-event guard to it. With no emit
         * callback the contacts are still forgotten, so no stale slot
         * survives the resize. */
        uint32_t i;
        for (i = 0; i < ISWS_MAX_POINTERS; i++) {
            if (m->slot_active[i]) {
                ti_mark_canceled(m, m->slot_android_id[i]);
            }
        }
        if (emit) {
            ti_cancel_all(m, emit, emit_ctx, 0);
        } else {
            for (i = 0; i < ISWS_MAX_POINTERS; i++) {
                m->slot_active[i] = 0;
                m->slot_android_id[i] = 0;
                m->slot_last_x[i] = 0.0f;
                m->slot_last_y[i] = 0.0f;
            }
        }
    }
    ti_bar_clear_all(m);
    m->map = *map;
    m->map_set = 1;
}

void ti_mapper_reset(ti_mapper_t *m) {
    uint32_t i;
    if (!m) return;
    for (i = 0; i < ISWS_MAX_POINTERS; i++) {
        m->slot_active[i] = 0;
        m->slot_android_id[i] = 0;
        m->slot_last_x[i] = 0.0f;
        m->slot_last_y[i] = 0.0f;
    }
    ti_clear_all_canceled(m);
    ti_bar_clear_all(m);
}

uint32_t ti_mapper_active_count(const ti_mapper_t *m) {
    if (!m) return 0;
    return ti_active_count(m);
}

uint32_t ti_mapper_feed(ti_mapper_t *m, const ti_motion_t *ev,
                        ti_emit_fn emit, void *emit_ctx) {
    uint32_t before;
    uint32_t i;
    uint32_t h;
    if (!m || !ev || !emit) return 0;
    before = m->stats.emitted;
    if (!m->map_set) {
        m->stats.ignored_actions++;
        return 0;
    }
    if (ev->masked_action == TI_ACTION_OTHER) {
        m->stats.ignored_actions++;
        return 0;
    }
    if (ev->pointer_count > ISWS_MAX_POINTERS) {
        /* The caller promised pointer_count entries; more than the
         * table holds cannot be represented. Count it as ignored
         * rather than reading past the array. */
        m->stats.ignored_actions++;
        return 0;
    }

    if (ev->masked_action == TI_ACTION_DOWN) {
        uint32_t idx = ev->pointer_index;
        float cx = 0.0f;
        float cy = 0.0f;
        int inside = 0;
        int slot = -1;
        if (ev->pointer_count == 0 || idx >= ev->pointer_count) {
            m->stats.ignored_actions++;
            return 0;
        }
        ti_clear_canceled(m, ev->pointers[idx].android_id);
        inside = isws_screen_to_client(&m->map,
                                       ev->pointers[idx].x,
                                       ev->pointers[idx].y, &cx, &cy);
        if (inside != 0) {
            /* DOWN in a letterbox bar: no contact begins. A tap on a
             * black bar must not become a tap on the app edge (F3). */
            ti_bar_note(m, ev->pointers[idx].android_id,
                        ev->pointers[idx].x, ev->pointers[idx].y);
            m->stats.dropped_down_outside++;
            return 0;
        }
        ti_bar_clear(m, ev->pointers[idx].android_id);
        slot = ti_find_slot(m, ev->pointers[idx].android_id);
        if (slot < 0) {
            slot = ti_alloc_slot(m, ev->pointers[idx].android_id);
            if (slot < 0) {
                m->stats.dropped_no_slot++;
                return 0;
            }
        }
        /* Re-DOWN for a slot that is already down: re-emit DOWN at the
         * new position. The client treats it as a fresh contact. */
        ti_emit_one(m, emit, emit_ctx, ISWS_TOUCH_DOWN, (uint32_t)slot,
                    ti_active_count(m), cx, cy, ev->timestamp_ns);
        return m->stats.emitted - before;
    }

    if (ev->masked_action == TI_ACTION_MOVE) {
        /* Historical samples first, oldest first, per pointer. A
         * historical sample for a pointer with no slot is a contact
         * whose DOWN was dropped (for example it began in a bar and
         * slid in): start it with a DOWN at that sample (F5). */
        uint32_t history = ev->history_count < TI_MAX_HISTORY ? ev->history_count : TI_MAX_HISTORY;
        for (h = 0; h <= history; h++) {
            int current = h == history;
            int64_t ts = ev->timestamp_ns;
            if (!current && ev->hist_time_ns[h]) ts = ev->hist_time_ns[h];
            for (i = 0; i < ev->pointer_count; i++) {
                float cx = 0.0f;
                float cy = 0.0f;
                float x = current ? ev->pointers[i].x : ev->hist_x[h][i];
                float y = current ? ev->pointers[i].y : ev->hist_y[h][i];
                int outside = isws_screen_to_client(&m->map, x, y, &cx, &cy);
                int slot = ti_find_slot(m, ev->pointers[i].android_id);
                uint32_t action = ISWS_TOUCH_MOVE;
                if (slot < 0) {
                    if (ti_is_canceled(m, ev->pointers[i].android_id)) {
                        m->stats.dropped_canceled_move++;
                        continue;
                    }
                    if (outside) continue; /* don't start a contact until it enters the guest */
                    slot = ti_alloc_slot(m, ev->pointers[i].android_id);
                    if (slot < 0) {
                        m->stats.dropped_no_slot++;
                        continue;
                    }
                    action = ISWS_TOUCH_DOWN;
                    ti_bar_enter(m, ev->pointers[i].android_id, &cx, &cy);
                } else if (cx == m->slot_last_x[slot] && cy == m->slot_last_y[slot]) {
                    m->stats.dropped_dup_move++;
                    continue;
                }
                ti_emit_one(m, emit, emit_ctx, action, (uint32_t)slot, ti_active_count(m), cx, cy, ts);
            }
        }
        return m->stats.emitted - before;
    }

    if (ev->masked_action == TI_ACTION_UP) {
        uint32_t idx = ev->pointer_index;
        float cx = 0.0f;
        float cy = 0.0f;
        int slot = -1;
        uint32_t count = 0;
        if (ev->pointer_count == 0 || idx >= ev->pointer_count) {
            m->stats.ignored_actions++;
            return 0;
        }
        ti_clear_canceled(m, ev->pointers[idx].android_id);
        ti_bar_clear(m, ev->pointers[idx].android_id);
        slot = ti_find_slot(m, ev->pointers[idx].android_id);
        if (slot < 0) {
            m->stats.dropped_unknown_up++;
            return 0;
        }
        /* Clamped: a finger that lifts outside the frame must still
         * lift, at the edge (F3). */
        (void)isws_screen_to_client(&m->map, ev->pointers[idx].x,
                                    ev->pointers[idx].y, &cx, &cy);
        count = ti_active_count(m);
        ti_emit_one(m, emit, emit_ctx, ISWS_TOUCH_UP, (uint32_t)slot,
                    count, cx, cy, ev->timestamp_ns);
        m->slot_active[slot] = 0;
        m->slot_android_id[slot] = 0;
        return m->stats.emitted - before;
    }

    if (ev->masked_action == TI_ACTION_CANCEL) {
        /* Android CANCEL applies to every pointer (F2). The changed
         * pointer index is irrelevant. */
        ti_clear_all_canceled(m);
        ti_bar_clear_all(m);
        if (ti_active_count(m) == 0) {
            m->stats.ignored_actions++;
            return 0;
        }
        ti_cancel_all(m, emit, emit_ctx, ev->timestamp_ns);
        return m->stats.emitted - before;
    }

    m->stats.ignored_actions++;
    return 0;
}
