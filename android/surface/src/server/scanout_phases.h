/* SPDX-License-Identifier: MIT
 * Passive diagnostic for a bounded run. Stores metadata only, never pixels.
 * The reader serializes start/stop; Binder callbacks may outlive a session. */
#pragma once
#include <android/surface_control.h>
#include <stdbool.h>
#include <stdint.h>

enum phase_flags {
    PHASE_ACQUIRE_FD = 1, PHASE_COMMIT_REGISTERED = 2, PHASE_LAYER_STATS = 4,
    PHASE_RELEASE_FD = 8, PHASE_PRESENT_FD = 16, PHASE_ACK_SENT = 32,
    PHASE_STALE = 64, PHASE_REJECTED = 128, PHASE_VOTE60 = 256, PHASE_OWN_PRIVATE = 512,
    PHASE_TWO_CREDITS = 1024, PHASE_OVERLAP = 2048
};
struct phase_ack { int64_t entry, ack, latch; unsigned flags; };

int64_t phase_now(void);
unsigned phase_accept(uint64_t gen, uint64_t frame, bool acquire);
void phase_handle(unsigned slot);
void phase_reject(unsigned slot);
void phase_prepare(unsigned slot, ASurfaceTransaction *txn, ASurfaceControl *layer, unsigned flags);
void phase_apply(unsigned slot);
void phase_return(unsigned slot);
void phase_complete(unsigned slot, uint64_t gen, uint64_t frame, const struct phase_ack *ack);
void phase_private_display(int id);
void phase_open(void);
void phase_close(void);
