/* Exercise full socket sessions and independently delayed Binder callbacks. */
#define main lifecycle_suite
#include "test_scanout.c"
#undef main

static int connect_mode(unsigned offer, unsigned ready, uint64_t *gen) {
    hello.h.value = offer;
    int fd = open_helper();
    struct iwsc_reply r = reply(fd, IWSC_READY, NULL);
    assert(r.h.value == ready && r.h.generation);
    *gen = r.h.generation;
    return fd;
}

static void fence_reply(int fd, uint64_t gen, uint64_t frame_id, uint64_t prev, char expected) {
    int fds[2];
    struct iwsc_reply r = reply(fd, IWSC_COMPLETE, fds);
    assert(r.h.generation == gen && r.h.frame == frame_id && r.released == prev && r.h.value == IWSC_RELEASE_FD);
    char ch;
    assert(read(fds[0], &ch, 1) == 1 && ch == expected);
    close(fds[0]);
}

static void drain(int fd, uint64_t gen) {
    struct iwsc_header h = {.magic=IWSC_MAGIC,.op=IWSC_DRAIN,.generation=gen};
    send_fds(fd, &h, sizeof(h), NULL, 0);
}

static void first_latch(int fd, uint64_t gen) {
    send_frame(fd,frame(gen,1),-1,desc);
    ASurfaceTransaction first = next_tx(); assert(first.backpressure);
    complete(first,true,-1,-1);
    struct iwsc_reply r=reply(fd,IWSC_COMPLETE,NULL); assert(r.h.frame==1 && !r.released);
}

int main(void) {
    assert(lifecycle_suite() == 0 && backpressure_calls == 0); /* legacy HELLO stays one credit */
    int initial = fd_count();
    alarm(15);
    ANativeWindow *w = test_window_create(400,800);
    isws_info_t map;
    assert(!isws_compute_mapping(400,800,200,400,0,&map));
    assert(scanout_start());
    scanout_target(w, getpid(), &map);
    unsigned two = IWSC_AHB | IWSC_TWO_CREDITS;
    uint64_t gen;
    int fd = connect_mode(two, two, &gen);
    send_frame(fd,frame(gen,1),-1,desc); ASurfaceTransaction first = next_tx();
    assert(first.backpressure);
    /* A second FRAME can be sent before the first ACK, including during
     * initial backpressure activation. There is no new sender-side barrier. */
    send_frame(fd,frame(gen,5),-1,desc);
    complete(first,true,-1,-1); assert(reply(fd,IWSC_COMPLETE,NULL).h.frame==1);
    ASurfaceTransaction a = next_tx();
    send_frame(fd,frame(gen,8),-1,desc); ASurfaceTransaction b = next_tx();
    assert(!a.backpressure && !b.backpressure && a.context != b.context && !readable(fd,0));
    int pipefd[2]; assert(pipe(pipefd) == 0);
    assert(write(pipefd[1], "A", 1) == 1);
    complete(b, true, pipefd[0], -1); fence_reply(fd,gen,8,5,'A');
    /* Frame 8 displaced 5 even though 5's own callback has not run. Reuse
     * the free callback slot for a different frame before completing 5. */
    send_frame(fd,frame(gen,19),-1,desc); ASurfaceTransaction c = next_tx();
    assert(c.context == b.context && c.context != a.context && !c.backpressure);
    assert(write(pipefd[1], "B", 1) == 1);
    complete(c, true, pipefd[0], -1); fence_reply(fd,gen,19,8,'B');
    complete(a,true,-1,-1);
    struct iwsc_reply r = reply(fd,IWSC_COMPLETE,NULL);
    assert(r.h.frame == 5 && r.released == 1 && r.h.generation == gen);
    drain(fd,gen); ASurfaceTransaction d = next_tx(); assert(d.detach);
    assert(write(pipefd[1], "C", 1) == 1);
    complete(d,true,pipefd[0],-1); fence_reply(fd,gen,0,19,'C'); close(fd);

    fd=connect_mode(two,two,&gen);
    first_latch(fd,gen);
    send_frame(fd,frame(gen,2),-1,desc); a=next_tx();
    send_frame(fd,frame(gen,3),-1,desc); b=next_tx();
    send_frame(fd,frame(gen,4),-1,desc); reply(fd,IWSC_DECLINED,NULL); close(fd); /* attempted third credit */
    complete(b,false,-1,-1);
    fd=open_helper(); reply(fd,IWSC_DECLINED,NULL); close(fd); /* one old context still occupied */
    complete(a,false,-1,-1);

    fd=connect_mode(two,two,&gen);
    send_frame(fd,frame(gen,10),-1,desc); a=next_tx();
    drain(fd,gen); reply(fd,IWSC_DECLINED,NULL); close(fd); /* early drain even with spare slot */
    complete(a,false,-1,-1);

    fd=connect_mode(two,two,&gen);
    send_frame(fd,frame(gen,1),-1,desc); a=next_tx();
    send_frame(fd,frame(gen,2),-1,desc);
    reply(fd,IWSC_DECLINED,NULL); close(fd); /* 1 s bounded activation, no fabricated latch */
    complete(a,false,-1,-1);

    fd=connect_mode(two,two,&gen);
    first_latch(fd,gen);
    send_frame(fd,frame(gen,2),-1,desc); a=next_tx();
    send_frame(fd,frame(gen,3),-1,desc); b=next_tx();
    scanout_target(NULL,0,NULL); close(fd); scanout_target(w,getpid(),&map);
    complete(b,false,-1,-1); complete(a,false,-1,-1); /* stale, no release replay */

    fd=connect_mode(IWSC_AHB,IWSC_AHB,&gen);
    send_frame(fd,frame(gen,1),-1,desc); a=next_tx(); assert(!a.backpressure);
    send_frame(fd,frame(gen,2),-1,desc); reply(fd,IWSC_DECLINED,NULL); close(fd);
    complete(a,false,-1,-1);
    pthread_mutex_lock(&s.lock); s.set_backpressure=NULL; pthread_mutex_unlock(&s.lock);
    fd=connect_mode(two,IWSC_AHB,&gen); close(fd); /* API 29 downgrade */
    hello.h.value = two | 0x200u; fd=open_helper(); reply(fd,IWSC_DECLINED,NULL); close(fd);
    scanout_stop();
    close(pipefd[0]); close(pipefd[1]); test_window_destroy(w);
    assert(fd_count()==initial && !layers && imports==releases);
    puts("IWC1: 1/2 credits, reverse completion and fence identity, slot reuse, drain, teardown and downgrade passed");
}
