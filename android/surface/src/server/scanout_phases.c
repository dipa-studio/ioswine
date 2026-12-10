/* SPDX-License-Identifier: MIT */
#define _GNU_SOURCE
#include "scanout_phases.h"
#include <dlfcn.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdio.h>
#include <time.h>

/* Large enough for an eight-second 120-Hz run. Stop sampling at capacity,
 * never overwrite a live callback's row. No per-frame formatting or output. */
enum { PHASE_CAPACITY = 1024 };
struct phase_row {
    uint64_t gen, frame;
    int64_t accepted, handle, apply, returned, commit, complete, latch, ack;
    uintptr_t commit_cookie;
    unsigned flags;
    int display;
};
static struct {
    pthread_mutex_t lock;
    struct phase_row rows[PHASE_CAPACITY];
    unsigned used, overflow;
    uintptr_t serial;
    uint64_t voted_gen;
    int display;
    bool open;
    void (*on_commit)(ASurfaceTransaction *, void *, ASurfaceTransaction_OnCommit);
    void (*vote)(ASurfaceTransaction *, ASurfaceControl *, float, int8_t, int8_t);
} phases = {.lock=PTHREAD_MUTEX_INITIALIZER, .display=-1};

int64_t phase_now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

void phase_open(void) {
    pthread_mutex_lock(&phases.lock);
    phases.on_commit = dlsym(RTLD_DEFAULT, "ASurfaceTransaction_setOnCommit");
    phases.vote = dlsym(RTLD_DEFAULT, "ASurfaceTransaction_setFrameRateWithChangeStrategy");
    phases.open = true;
    phases.used = phases.overflow = 0;
    phases.display = -1;
    phases.voted_gen = 0;
    pthread_mutex_unlock(&phases.lock);
}

void phase_private_display(int id) {
    pthread_mutex_lock(&phases.lock);
    phases.display = id > 0 ? id : -1;
    pthread_mutex_unlock(&phases.lock);
}

unsigned phase_accept(uint64_t gen, uint64_t frame, bool acquire) {
    int64_t now = phase_now();
    unsigned slot = 0;
    pthread_mutex_lock(&phases.lock);
    if (phases.open && phases.used < PHASE_CAPACITY) {
        slot = ++phases.used;
        phases.rows[slot-1] = (struct phase_row){.gen=gen, .frame=frame, .accepted=now,
            .flags=(acquire ? PHASE_ACQUIRE_FD : 0) | (phases.display > 0 ? PHASE_OWN_PRIVATE : 0),
            .display=phases.display};
    } else if (phases.open) ++phases.overflow;
    pthread_mutex_unlock(&phases.lock);
    return slot;
}

/* Reader-only columns. They are immutable before callback registration (or
 * written only by the reader) and the dump happens after the reader joins. */
void phase_handle(unsigned slot) { if (slot) phases.rows[slot-1].handle = phase_now(); }
void phase_apply(unsigned slot) { if (slot) phases.rows[slot-1].apply = phase_now(); }
void phase_return(unsigned slot) { if (slot) phases.rows[slot-1].returned = phase_now(); }
void phase_reject(unsigned slot) { if (slot) phases.rows[slot-1].flags |= PHASE_REJECTED; }

static void committed(void *ctx, ASurfaceTransactionStats *stats) {
    (void)stats; /* no present/release fence access is valid in OnCommit */
    int64_t entry = phase_now();
    uintptr_t cookie = (uintptr_t)ctx;
    unsigned i = (cookie - 1) % PHASE_CAPACITY;
    pthread_mutex_lock(&phases.lock);
    if (phases.open && i < phases.used && phases.rows[i].commit_cookie == cookie)
        phases.rows[i].commit = entry;
    pthread_mutex_unlock(&phases.lock);
}

void phase_prepare(unsigned slot, ASurfaceTransaction *t, ASurfaceControl *layer, unsigned flags) {
    if (!slot) return;
    pthread_mutex_lock(&phases.lock);
    struct phase_row *r = &phases.rows[slot-1];
    r->flags |= flags;
#ifdef IOSWINE_PRIVATE_VOTE60
    if (phases.vote && (r->flags & PHASE_OWN_PRIVATE) && phases.display == r->display && phases.voted_gen != r->gen) {
        phases.vote(t, layer, 60.0f, 0 /* DEFAULT */, 0 /* ONLY_IF_SEAMLESS */);
        phases.voted_gen = r->gen;
        r->flags |= PHASE_VOTE60;
    }
#else
    (void)layer;
#endif
    if (phases.on_commit && phases.serial <= UINTPTR_MAX / PHASE_CAPACITY - 1) {
        /* The fixed slot number is encoded in a process-lifetime cookie. An
         * unexpected late OnCommit cannot attribute an old generation to a new run. */
        r->commit_cookie = phases.serial++ * PHASE_CAPACITY + slot;
        r->flags |= PHASE_COMMIT_REGISTERED;
        phases.on_commit(t, (void *)r->commit_cookie, committed);
    }
    pthread_mutex_unlock(&phases.lock);
}

void phase_complete(unsigned slot, uint64_t gen, uint64_t frame, const struct phase_ack *ack) {
    if (!slot) return;
    pthread_mutex_lock(&phases.lock);
    if (phases.open && slot <= phases.used && phases.rows[slot-1].gen == gen && phases.rows[slot-1].frame == frame) {
        struct phase_row *r = &phases.rows[slot-1];
        r->complete = ack->entry;
        r->ack = ack->ack;
        r->latch = ack->latch;
        r->flags |= ack->flags;
    }
    pthread_mutex_unlock(&phases.lock);
}

void phase_close(void) {
    pthread_mutex_lock(&phases.lock);
    if (phases.open) {
        phases.open = false;
        /* No observer writes in the measured window. app_process redirects
         * stderr to the run-specific display.log. Missing timestamps stay 0. */
        for (unsigned i=0; i<phases.used; ++i) {
            const struct phase_row *r = &phases.rows[i];
            fprintf(stderr, "IWPHASE %016" PRIx64 " %" PRIu64 " %d %x %" PRId64 " %" PRId64
                    " %" PRId64 " %" PRId64 " %" PRId64 " %" PRId64 " %" PRId64 " %" PRId64 "\n",
                    r->gen,r->frame,r->display,r->flags,r->accepted,r->handle,r->apply,r->returned,
                    r->commit,r->complete,r->latch,r->ack);
        }
        fprintf(stderr, "IWPHASE_END rows=%u overflow=%u commit_api=%d\n", phases.used,phases.overflow,!!phases.on_commit);
        fflush(stderr);
    }
    pthread_mutex_unlock(&phases.lock);
}
