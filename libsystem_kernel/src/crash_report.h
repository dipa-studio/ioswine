#pragma once
#include <stdint.h>
#include <stddef.h>
#include "image_infos.h"

struct lsk_sigcontext_a64 {
    uint64_t fault_address;
    uint64_t regs[31];
    uint64_t sp;
    uint64_t pc;
    uint64_t pstate;
};

struct lsk_crash_gate {
    volatile uint64_t first_tid;
    volatile int first_done;
    volatile uint64_t write_lock;
};

struct lsk_image_match {
    uint64_t base;
    uint64_t offset;
    char name[96];
};

struct lsk_crash_ctx {
    int sig;
    uint64_t tid;
    uint64_t fault_addr;
    const struct lsk_sigcontext_a64 *mc;
    const struct iosw_dyld_all_image_infos *dyld_infos;
    uint64_t lsk_base;
    int include_apple_probes;
    void (*on_first_after_write)(void *arg);
    void *on_first_arg;
};

int lsk_addr_readable(uint64_t addr, size_t len);
uint64_t lsk_strip_pac(uint64_t val);

int lsk_lookup_image_addr(uint64_t raw_addr,
                          const struct iosw_dyld_all_image_infos *infos,
                          uint64_t lsk_base,
                          struct lsk_image_match *out);

size_t lsk_crash_format(char *out, size_t cap, const struct lsk_crash_ctx *ctx);

/* Format into a stack buffer and emit atomically under the spin gate.
 * Guarantees the first faulting thread writes completely before any
 * concurrent secondary crashing thread writes or returns.
 * Returns 0 on success, -1 on same-thread re-entrancy. */
int lsk_crash_report_emit(struct lsk_crash_gate *gate,
                          int fd,
                          const struct lsk_crash_ctx *ctx,
                          int *out_is_first);

/* Format a SIGQUIT/SIGUSR2 per-thread frame dump into a stack buffer
 * and write it atomically under *lock. */
void lsk_dump_frames_emit(volatile int *lock,
                          int fd,
                          uint64_t tid,
                          uint32_t tsd3,
                          const struct lsk_sigcontext_a64 *mc,
                          const struct iosw_dyld_all_image_infos *infos,
                          uint64_t lsk_base);
