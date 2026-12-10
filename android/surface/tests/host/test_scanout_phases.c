#define main scanout_lifecycle_suite
#include "test_scanout.c"
#undef main
#include "scanout_phases.c"

static unsigned votes;
void ASurfaceTransaction_setOnCommit(ASurfaceTransaction *t, void *ctx, ASurfaceTransaction_OnCommit cb) {
    assert(ctx && cb);
    t->commit_context = ctx; t->commit = cb;
}
void ASurfaceTransaction_setFrameRateWithChangeStrategy(ASurfaceTransaction *t, ASurfaceControl *layer,
                                                        float hz, int8_t compat, int8_t strategy) {
    assert(t->layer == layer && hz == 60 && compat == 0 && strategy == 0); ++votes;
}

int main(void) {
    assert(scanout_lifecycle_suite() == 0);
    assert(!votes); /* no positive private display authorization in the Activity tests */
    int initial = fd_count();
    alarm(15);
    ANativeWindow *w = test_window_create(400, 800);
    isws_info_t map;
    assert(!isws_compute_mapping(400, 800, 200, 400, 0, &map));
    assert(scanout_start()); scanout_target(w, getpid(), &map);
    phase_private_display(30);
    int fd = open_helper(); uint64_t gen = reply(fd, IWSC_READY, NULL).h.generation;
    send_frame(fd, frame(gen, 1), -1, desc);
    ASurfaceTransaction t = next_tx();
    assert(t.commit && votes == 1 && !readable(fd, 0));
    t.commit(t.commit_context, NULL);
    assert(!readable(fd, 0)); /* OnCommit must never acknowledge / grant credit */
    complete(t, true, -1, -1);
    assert(reply(fd, IWSC_COMPLETE, NULL).h.frame == 1);
    send_frame(fd, frame(gen, 2), -1, desc);
    ASurfaceTransaction t2 = next_tx();
    assert(t2.commit && t.commit_context != t2.commit_context && votes == 1);
    t2.commit(t2.commit_context, NULL); complete(t2, true, -1, -1); reply(fd, IWSC_COMPLETE, NULL);
    scanout_stop(); close(fd);
    struct phase_row *r = &phases.rows[0];
    assert(r->gen == gen && r->frame == 1 && r->display == 30 && r->accepted <= r->handle && r->handle <= r->apply &&
           r->apply <= r->returned && r->apply <= r->commit && r->commit <= r->complete && r->complete <= r->ack);
    assert(r->latch == 123456 && r->flags == (PHASE_COMMIT_REGISTERED | PHASE_ACK_SENT | PHASE_OWN_PRIVATE |
                                             PHASE_LAYER_STATS | PHASE_VOTE60));
#ifdef IOSWINE_SCANOUT_TWO_CREDITS
    assert(scanout_start()); scanout_target(w,getpid(),&map); phase_private_display(30);
    hello.h.value = IWSC_AHB | IWSC_TWO_CREDITS;
    fd = open_helper(); struct iwsc_reply ready = reply(fd,IWSC_READY,NULL); assert(ready.h.value == hello.h.value);
    uint64_t gen2 = ready.h.generation;
    send_frame(fd,frame(gen2,1),-1,desc); t=next_tx(); t.commit(t.commit_context,NULL);
    complete(t,true,-1,-1); reply(fd,IWSC_COMPLETE,NULL);
    send_frame(fd,frame(gen2,2),-1,desc); t=next_tx();
    send_frame(fd,frame(gen2,3),-1,desc); t2=next_tx();
    t2.commit(t2.commit_context,NULL); complete(t2,true,-1,-1); assert(reply(fd,IWSC_COMPLETE,NULL).released == 2);
    t.commit(t.commit_context,NULL); complete(t,true,-1,-1); assert(reply(fd,IWSC_COMPLETE,NULL).released == 1);
    scanout_stop(); close(fd);
    assert((phases.rows[1].flags & PHASE_TWO_CREDITS) && !(phases.rows[1].flags & PHASE_OVERLAP));
    assert((phases.rows[2].flags & PHASE_OVERLAP) && phases.rows[2].frame == 3 && phases.rows[1].frame == 2);
    assert(phases.rows[2].complete <= phases.rows[1].complete && backpressure_calls == 1);
#endif
    phase_open();
    phase_private_display(0);
    assert(phase_accept(gen+1, 1, false) == 1);
    t.commit(t.commit_context, NULL); /* opaque ticket from prior incarnation */
    struct phase_ack old = {.entry=12345};
    phase_complete(1, gen, 1, &old);
    assert(!r->commit && !r->complete && r->display == -1);
    phases.used = PHASE_CAPACITY;
    assert(!phase_accept(1, 1, false) && phases.overflow == 1);
    phases.used = 1; phase_close(); test_window_destroy(w);
    assert(fd_count() == initial);
    puts("Passive phases: commit != credit, monotonic receipt slots, private vote, stale callbacks, overflow passed");
}
