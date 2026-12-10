/* SIGQUIT diagnostics for threads blocked in dispatch_sync (23G90 libdispatch).
 *
 * _dispatch_sync_f_slow (0x1be01e0ec) builds its dispatch_sync_context on the
 * stack and __DISPATCH_WAIT_FOR_QUEUE__ (0x1be01e47c) sleeps on the context's
 * thread event, so the ulock address recorded for a sleeping waiter locates
 * the context:
 *   +0 dc_flags  +40 dc_ctxt (== &dsc)  +48 dc_data (wlh, -4 = ANON)
 *   +56 dc_other (top queue)  +96 dsc_event.dte_value  +100 dsc_waiter (TSD[3])
 * Queues (dispatch_queue_s): +24 do_targetq, +56 dq_state, +64 dq_serialnum,
 * +72 dq_label, +80 dq_atomic_flags (low 16 bits = dq_width).
 * Every guest read goes through lsk_copy_bytes: a waiter can return and reuse
 * its stack while the dump runs. */
#include <stddef.h>
#include <stdint.h>
#include "dispatch_dump.h"
#include "bsd_io.h"
#include "thread_debug.h"
#ifndef DISPATCH_DUMP_HOST_TEST
#include "linux.h"
#endif

struct dd_buf {
    char data[512];
    size_t len;
};

static void dd_str(struct dd_buf *b, const char *s) {
    while (*s && b->len < sizeof(b->data) - 1) b->data[b->len++] = *s++;
}
static void dd_hex(struct dd_buf *b, uint64_t v) {
    static const char hex[] = "0123456789abcdef";
    char tmp[16];
    int n = 0;
    do {
        tmp[n++] = hex[v & 0xf];
        v >>= 4;
    } while (v && n < 16);
    dd_str(b, "0x");
    while (n && b->len < sizeof(b->data) - 1) b->data[b->len++] = tmp[--n];
}
static void dd_dec(struct dd_buf *b, uint64_t v) {
    char tmp[20];
    int n = 0;
    do {
        tmp[n++] = (char)('0' + v % 10);
        v /= 10;
    } while (v && n < 20);
    while (n && b->len < sizeof(b->data) - 1) b->data[b->len++] = tmp[--n];
}
static int rd64(uint64_t addr, uint64_t *out) {
    if (addr < 0x1000 || (addr & 7)) return 0;
    return lsk_copy_bytes(out, (const void *)(uintptr_t)addr, 8) == 0;
}
static int rd32(uint64_t addr, uint32_t *out) {
    if (addr < 0x1000 || (addr & 3)) return 0;
    return lsk_copy_bytes(out, (const void *)(uintptr_t)addr, 4) == 0;
}
static uint64_t strip(uint64_t p) { return p & 0x0000ffffffffffffULL; }

/* Decode dq_state (libdispatch queue_internal.h bit layout). */
static void lsk_dispatch_state_str(struct dd_buf *b, uint64_t s) {
    uint32_t owner = (uint32_t)s & 0xfffffffcu;
    dd_str(b, " state=");
    dd_hex(b, s);
    dd_str(b, " owner=");
    if (owner) dd_hex(b, owner); else dd_str(b, "none");
    if (s & 0x2) dd_str(b, " uncontended-sync");
    unsigned qos = (unsigned)((s >> 32) & 7);
    if (qos) { dd_str(b, " max-qos="); dd_dec(b, qos); }
    if (s & (1ULL << 35)) dd_str(b, " received-sync-wait");
    unsigned role = (unsigned)((s >> 36) & 3);
    dd_str(b, role == 2 ? " role=base-wlh" : role == 1 ? " role=base-anon" : role ? " role=inner?" : " role=inner");
    if (s & (1ULL << 38)) dd_str(b, " ENQUEUED");
    if (s & (1ULL << 39)) dd_str(b, " dirty");
    if (s & (1ULL << 40)) dd_str(b, " pending-barrier");
    if (s & (1ULL << 54)) dd_str(b, " IN-BARRIER");
    /* Width: WIDTH_FULL_BIT (bit 53) minus the used width in 2^41 units. */
    uint64_t used = (s >> 41) & 0x1fff;
    dd_str(b, " width-used=");
    dd_dec(b, used);
    uint64_t susp = s >> 58;
    if (susp) { dd_str(b, " suspend="); dd_dec(b, susp); }
    if ((s >> 55) & 3) dd_str(b, " INACTIVE");
}

/* Locate the dispatch_sync context for a thread-event waiter sleeping on
 * `addr`; 0 when the word is not inside one. */
uint64_t lsk_dispatch_sync_context(uint64_t addr) {
    uint64_t dsc = addr - 96, self = 0;
    uint32_t waiter = 0;
    if (rd64(dsc + 40, &self) && strip(self) == dsc && rd32(dsc + 100, &waiter) && waiter && (waiter & 3) == 3)
        return dsc;
    return 0;
}

/* Format one waiter: context, top queue and its target chain. Returns the
 * line count written through `emit` (one call per line). */
int lsk_dispatch_describe(long tid, uint64_t addr, void (*emit)(const char *, size_t)) {
    uint64_t dsc = lsk_dispatch_sync_context(addr);
    if (!dsc) return 0;
    uint64_t flags = 0, wlh = 0, dq = 0;
    uint32_t waiter = 0;
    rd64(dsc, &flags);
    rd64(dsc + 48, &wlh);
    rd64(dsc + 56, &dq);
    rd32(dsc + 100, &waiter);
    struct dd_buf b = {.len = 0};
    dd_str(&b, "[lsk DSYNC] tid=");
    dd_hex(&b, (uint64_t)tid);
    dd_str(&b, " waiter=");
    dd_hex(&b, waiter);
    dd_str(&b, " dsc=");
    dd_hex(&b, dsc);
    dd_str(&b, " dc_flags=");
    dd_hex(&b, flags);
    dd_str(&b, " wlh=");
    if (wlh == (uint64_t)-4) dd_str(&b, "ANON"); else dd_hex(&b, wlh);
    dd_str(&b, "\n");
    emit(b.data, b.len);
    int lines = 1;
    dq = strip(dq);
    for (int depth = 0; dq && depth < 8; depth++) {
        uint64_t state = 0, serial = 0, label = 0, target = 0;
        uint32_t aflags = 0;
        b.len = 0;
        dd_str(&b, "[lsk DSYNC]   ");
        dd_str(&b, depth ? "target dq=" : "queue dq=");
        dd_hex(&b, dq);
        if (!rd64(dq + 56, &state)) {
            dd_str(&b, " unreadable\n");
            emit(b.data, b.len);
            return lines + 1;
        }
        rd64(dq + 64, &serial);
        rd64(dq + 72, &label);
        rd32(dq + 80, &aflags);
        rd64(dq + 24, &target);
        dd_str(&b, " serial=");
        dd_dec(&b, serial);
        dd_str(&b, " label=\"");
        char name[48];
        label = strip(label);
        if (label && lsk_copy_bytes(name, (const void *)(uintptr_t)label, sizeof(name)) == 0) {
            for (size_t i = 0; i < sizeof(name) && name[i]; i++) {
                char c = name[i];
                char one[2] = {(c >= 32 && c < 127 && c != '"') ? c : '?', 0};
                dd_str(&b, one);
            }
        }
        dd_str(&b, "\" width=");
        dd_dec(&b, aflags & 0xffff);
        lsk_dispatch_state_str(&b, state);
        dd_str(&b, "\n");
        emit(b.data, b.len);
        lines++;
        uint64_t next = strip(target);
        if (next == dq) break;
        dq = next;
    }
    return lines;
}

#ifndef DISPATCH_DUMP_HOST_TEST
static void emit_stderr(const char *s, size_t n) { sys_write(2, s, n); }

void lsk_dispatch_dump_waiters(void) {
    for (unsigned i = 0; i < 64; i++) {
        struct ulock_dbg d;
        if (!lsk_ulock_dbg_read(i, &d)) continue;
        unsigned op = d.op & 0xff;
        if (op != 1 && op != 2) continue; /* COMPARE_AND_WAIT (thread event), UNFAIR_LOCK (main event) */
        lsk_dispatch_describe(d.tid, d.addr, emit_stderr);
    }
}
#endif
