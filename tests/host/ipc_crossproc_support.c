/* Platform/other kobjects used by standalone IPC and IOSurface fixtures. */
#define _GNU_SOURCE
#include <assert.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include "iosurface.h"

uint64_t _mach_absolute_time(void) {
    struct timespec t;
    assert(!clock_gettime(CLOCK_MONOTONIC, &t));
    return t.tv_sec * UINT64_C(1000000000) + t.tv_nsec;
}
int _mach_timebase_info(uint32_t *p) { p[0] = p[1] = 1; return 0; }
int _mach_vm_allocate(uint32_t task, uint64_t *a, uint64_t size, int flags) {
    (void)task; (void)flags;
    void *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) return KERN_RESOURCE_SHORTAGE;
    *a = (uintptr_t)p;
    return KERN_SUCCESS;
}
int _mach_vm_deallocate(uint32_t task, uint64_t addr, uint64_t n) {
    (void)task;
    assert(!munmap((void *)(uintptr_t)addr, n));
    return 0;
}
int iosurface_host_alloc(uint64_t n, int *out, void **base) {
    int fd = memfd_create("crossproc-surface", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    assert(fd >= 0 && !ftruncate(fd, n) && !fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW));
    *base = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    assert(*base != MAP_FAILED);
    *out = fd;
    return 0;
}
void iosurface_host_free(int fd, void *p, uint64_t n) { assert(!munmap(p, n) && !close(fd)); }
int iosurface_host_event_map(uint64_t **w, const uint64_t **r) { (void)w; (void)r; abort(); }
void iosurface_host_event_unmap(const void *p) { (void)p; abort(); }
long iosurface_host_event_futex(uint32_t *w, int op, uint32_t v, const void *t) {
    (void)w; (void)op; (void)v; (void)t; abort();
}
long lsk_copy_bytes(void *d, const void *s, size_t n) { memcpy(d, s, n); return 0; }
const char *lsk_getenv(const char *n) { return getenv(n); }
#define UNUSED_KOBJECT(fn) int fn(const mach_msg_header_t *h, uint32_t n, uint8_t *b, uint32_t c, uint32_t *r) \
    { (void)h; (void)n; (void)b; (void)c; (void)r; abort(); }
UNUSED_KOBJECT(launchd_process_msg)
UNUSED_KOBJECT(bks_display_process_msg)
UNUSED_KOBJECT(hidsys_process_msg)
UNUSED_KOBJECT(svchost_process_msg)
UNUSED_KOBJECT(notifyd_process_msg)
int hidsys_is_enabled(void) { return 0; }
void snapshot_init(void) {}
void carender_init(void) {}
void fakeboard_note_w00t(uint32_t s, uint32_t e) { (void)s; (void)e; abort(); }
int fakeboard_next_callout(uint8_t *b, uint32_t c, uint32_t *n, uint32_t *i) {
    (void)b; (void)c; (void)n; (void)i; return 0;
}
