/* dlerror (dyld API slot 15): per-thread, cleared on read, descriptive messages. */
#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/syscall.h>

#define IOSWINE_DLERROR_UNIT_TEST
#define DLERR_TID() ((int)syscall(SYS_gettid))
#include "dyld.h"
#include "sys.h"

#define GOOD_MH 0x100000000ull
uint64_t dyld_dlopen_why(const char *path, int mode, char *why, size_t cap) {
    (void)mode;
    if (why && cap) why[0] = 0;
    if (path && !strcmp(path, "/good")) return GOOD_MH;
    if (path && !strcmp(path, "/needs-dep") && why) snprintf(why, cap, "missing-dependency:@rpath/X.framework/X");
    return 0;
}
uint64_t dyld_dlsym_from(uint64_t h, const char *n, uint64_t caller) {
    (void)caller;
    return h == GOOD_MH && n && !strcmp(n, "ok") ? 0x1234 : 0;
}
int dyld_image_index_containing(uint64_t a) { return a >= GOOD_MH && a < GOOD_MH + 0x1000 ? 0 : -1; }

#include "../../loader/dyld_apis.c"

static void *other_thread(void *arg) {
    (void)arg;
    assert(dlerr_take() == NULL); /* main thread's error must not leak here */
    assert(!dlerr_dlopen("/thread-missing", 1));
    const char *e = dlerr_take();
    assert(e && !strcmp(e, "dlopen(/thread-missing, ...): image not found"));
    return NULL;
}

int main(void) {
    assert(dlerr_take() == NULL);
    assert(dlerr_dlopen("/good", 1) == GOOD_MH);
    assert(dlerr_take() == NULL);

    assert(!dlerr_dlopen("/missing/Foo.framework/Foo", 1));
    const char *e = dlerr_take();
    assert(e && !strcmp(e, "dlopen(/missing/Foo.framework/Foo, ...): image not found"));
    assert(dlerr_take() == NULL); /* cleared on read */

    assert(!dlerr_dlopen("/needs-dep", 1));
    e = dlerr_take();
    assert(e && !strcmp(e, "dlopen(/needs-dep, ...): missing-dependency:@rpath/X.framework/X"));

    assert(!dlerr_dlsym(GOOD_MH, "nope", 0));
    pthread_t t;
    assert(!pthread_create(&t, NULL, other_thread, NULL));
    assert(!pthread_join(t, NULL));
    e = dlerr_take();
    assert(e && !strcmp(e, "dlsym(0x100000000, nope): symbol not found"));
    assert(dlerr_take() == NULL);

    assert(dlerr_dlsym(GOOD_MH, "ok", 0) == 0x1234);
    assert(dlerr_take() == NULL);
    assert(dlerr_dlsym((uint64_t)-2, NULL, 0) == 0);
    e = dlerr_take();
    assert(e && !strcmp(e, "dlsym(0xfffffffffffffffe, (null)): symbol not found"));

    assert(dlerr_dlclose(GOOD_MH) == 0 && dlerr_take() == NULL);
    assert(dlerr_dlclose(0x42) == (uint64_t)-1);
    e = dlerr_take();
    assert(e && strstr(e, "dlclose(0x42") && strstr(e, "invalid handle"));

    char longp[1000];
    memset(longp, 'a', sizeof longp - 1);
    longp[sizeof longp - 1] = 0;
    assert(!dlerr_dlopen(longp, 0));
    e = dlerr_take();
    assert(e && strlen(e) == DLERR_LEN - 1);
    puts("loader_dlerror_test: ok");
    return 0;
}
