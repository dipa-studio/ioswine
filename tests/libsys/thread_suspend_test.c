/* Exercise the actual libSystem exports on both sides of pthread_create. */
#include <stdint.h>
#include <stdatomic.h>

typedef unsigned long pthread_t;
int pthread_create(pthread_t *, const void *, void *(*)(void *), void *);
int pthread_join(pthread_t, void **);
uint32_t mach_thread_self(void);
int thread_suspend(uint32_t);
int thread_resume(uint32_t);
extern uint32_t mach_task_self_;
int mach_port_destroy(uint32_t, uint32_t);
int usleep(unsigned);
int printf(const char *, ...);
void exit(int);

static uint32_t main_port;
static atomic_uint child_port, main_ticks, child_ticks;
static atomic_int child_done, main_done;

static void check(int ok, const char *what) {
    if (!ok) {
        printf("thread_suspend FAIL: %s\n", what);
        exit(1);
    }
}

static void exercise(uint32_t port, atomic_uint *ticks) {
    unsigned before = atomic_load(ticks);
    for (int i = 0; i < 2000 && atomic_load(ticks) == before; i++) usleep(1000);
    check(atomic_load(ticks) != before, "target made no progress before suspend");
    check(thread_suspend(port) == 0, "first suspend");
    before = atomic_load(ticks);
    check(thread_suspend(port) == 0, "nested suspend");
    check(thread_resume(port) == 0, "nested resume");
    usleep(20000);
    check(atomic_load(ticks) == before, "target ran while suspended");
    check(thread_resume(port) == 0, "final resume");
    for (int i = 0; i < 2000 && atomic_load(ticks) == before; i++) usleep(1000);
    check(atomic_load(ticks) != before, "target made no progress after resume");
    check(thread_resume(port) != 0, "unbalanced resume");
}

static void *worker(void *unused) {
    (void)unused;
    uint32_t port = mach_thread_self();
    check(port && port != main_port, "invalid pthread port");
    atomic_store(&child_port, port);
    while (!atomic_load(&child_done)) atomic_fetch_add(&child_ticks, 1);
    if (atomic_load(&child_done) == 2) return 0;
    exercise(main_port, &main_ticks);
    atomic_store(&main_done, 1);
    return 0;
}

int main(void) {
    main_port = mach_thread_self();
    check(main_port == 0x303, "unexpected main port");
    check(thread_suspend(0) != 0 && thread_suspend(0x103) != 0, "invalid port accepted");
    pthread_t t;
    check(pthread_create(&t, 0, worker, 0) == 0, "pthread_create");
    for (int i = 0; i < 2000 && !atomic_load(&child_port); i++) usleep(1000);
    uint32_t port = atomic_load(&child_port);
    check(port != 0, "pthread startup");
    exercise(port, &child_ticks);
    atomic_store(&child_done, 1);
    while (!atomic_load(&main_done)) atomic_fetch_add(&main_ticks, 1);
    check(pthread_join(t, 0) == 0, "pthread_join");
    check(thread_suspend(port) != 0 && thread_resume(port) != 0, "dead pthread accepted");

    atomic_store(&child_done, 0);
    atomic_store(&child_port, 0);
    check(pthread_create(&t, 0, worker, 0) == 0, "second pthread_create");
    for (int i = 0; i < 2000 && !atomic_load(&child_port); i++) usleep(1000);
    uint32_t new_port = atomic_load(&child_port);
    check(new_port && new_port != port && thread_suspend(port) != 0, "stale port reused");
    check(mach_port_destroy(mach_task_self_, new_port) == 0, "destroy live thread name");
    check(thread_suspend(new_port) != 0, "destroyed port still suspends live pthread");
    atomic_store(&child_done, 2);
    check(pthread_join(t, 0) == 0, "second pthread_join");
    printf("thread_suspend ok: pthread and main 0x303 stopped and resumed\n");
    return 0;
}
