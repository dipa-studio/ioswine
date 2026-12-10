typedef void (*SignalHandler)(int);
SignalHandler signal(int, SignalHandler);
int mach_vm_read(unsigned, uint64_t, uint64_t, uintptr_t *, unsigned *);
int vm_deallocate(unsigned, uintptr_t, uintptr_t);
int fileport_makeport(int, unsigned *), fileport_makefd(unsigned);
int sysctl(int *, unsigned, void *, size_t *, void *, size_t);

static void sigpipe_ignore(void) {
    int fd[2], error = 0;
    long written = 0;
    SignalHandler previous = signal(13, (SignalHandler)1); // Darwin SIGPIPE, SIG_IGN
    bool installed = previous != (SignalHandler)-1;
    if (installed && !pipe(fd)) {
        close(fd[0]);
        written = write(fd[1], "P", 1);
        error = *__error();
        close(fd[1]);
    }
    bool restored = installed && signal(13, previous) != (SignalHandler)-1;
    CHECK(__func__, restored && written == -1 && error == 32, "write=%ld errno=%d restored=%d", written, error, restored);
}
static void kevent_timer(void) {
    int kq = kqueue();
    struct kevent timer = {.ident=17, .filter=-7, .flags=1|0x10, .data=25}; // EV_ADD | EV_ONESHOT, milliseconds
    struct kevent event = {0};
    struct timespec timeout = {0, 200000000}, secondPeriod = {0, 50000000};
    uint64_t start = uptime_ns();
    int count = kevent(kq, &timer, 1, &event, 1, &timeout);
    uint64_t elapsed = uptime_ns() - start;
    struct kevent extra;
    int again = kevent(kq, 0, 0, &extra, 1, &secondPeriod);
    if (kq >= 0) close(kq);
    CHECK(__func__, count == 1 && event.ident == timer.ident && event.filter == timer.filter && !(event.flags & 0x4000) &&
          event.data >= 1 && elapsed >= 25000000 && elapsed <= 200000000 && again == 0,
          "count=%d data=%ld elapsed_us=%llu second_wait=%d", count, (long)event.data, (unsigned long long)(elapsed / 1000), again);
}
static void kevent_vnode(void) {
    char path[1024];
    const char *dir = getenv("TMPDIR");
    int n = dir ? snprintf(path, sizeof(path), "%s/cts-vnode.XXXXXX", dir) : -1;
    int fd = n > 0 && (size_t)n < sizeof(path) ? mkstemp(path) : -1, kq = kqueue();
    struct kevent change = {.ident=(uintptr_t)fd, .filter=-4, .flags=1|0x20, .fflags=2}; // EV_ADD | EV_CLEAR, NOTE_WRITE
    struct kevent event = {0};
    struct timespec timeout = {0, 200000000};
    int registered = -1, count = -1;
    if (fd >= 0 && kq >= 0) {
        registered = kevent(kq, &change, 1, 0, 0, &timeout);
        if (!registered && write(fd, "V", 1) == 1) count = kevent(kq, 0, 0, &event, 1, &timeout);
    }
    if (kq >= 0) close(kq);
    if (fd >= 0) { close(fd); unlink(path); }
    CHECK(__func__, count == 1 && event.ident == change.ident && event.filter == change.filter && !(event.flags & 0x4000) && (event.fflags & 2),
          "registered=%d count=%d fflags=0x%x", registered, count, event.fflags);
}
static void vm_read_and_fileport(void) {
    uint64_t stack[] = {uptime_ns(), 0x123456789abcdef0ULL};
    uintptr_t copy = 0;
    unsigned size = 0, port = 0;
    int vm = mach_vm_read(mach_task_self_, (uintptr_t)stack, sizeof(stack), &copy, &size);
    bool equal = !vm && copy && size == sizeof(stack) && !memcmp((void *)copy, stack, sizeof(stack));
    int freed = !vm ? vm_deallocate(mach_task_self_, copy, size) : -1;
    int fd[2], duplicate = -1, released = -1;
    bool transferred = false;
    if (!pipe(fd)) {
        /* Queue the byte before closing either end: a broken fileport must
         * produce a failed check rather than SIGPIPE or a blocking read. */
        if (write(fd[1], "F", 1) == 1 && !fileport_makeport(fd[0], &port) && port) {
            close(fd[1]); fd[1] = -1;
            close(fd[0]); fd[0] = -1;
            duplicate = fileport_makefd(port);
            released = mach_port_deallocate(mach_task_self_, port);
            char byte = 0;
            if (duplicate >= 0) {
                transferred = read(duplicate, &byte, 1) == 1 && byte == 'F';
                close(duplicate);
            }
        }
        if (fd[0] >= 0) close(fd[0]);
        if (fd[1] >= 0) close(fd[1]);
    }
    CHECK(__func__, equal && !freed && transferred && !released,
          "vm=%d bytes=%u equal=%d freed=%d transferred=%d port_release=%d", vm, size, equal, freed, transferred, released);
}
static void kern_proc_pid_starttime(void) {
    struct { int64_t sec; int32_t usec; uint8_t pad[20]; int32_t flags; uint8_t tail[612]; } info = {0};
    _Static_assert(sizeof(info) == 648 && offsetof(typeof(info), flags) == 32, "Darwin user64 kinfo_proc");
    int mib[] = {1, 14, 1, getpid()};
    size_t size = sizeof(info);
    int rc = sysctl(mib, 4, &info, &size, 0, 0);
    uint64_t now = clock_gettime_nsec_np(0 /* CLOCK_REALTIME */), start = 0, latency = 0;
    bool sane = info.sec > 0 && info.usec >= 0 && info.usec < 1000000 &&
        !__builtin_mul_overflow((uint64_t)info.sec, 1000000000ULL, &start) &&
        !__builtin_add_overflow(start, (uint64_t)info.usec * 1000, &start) && now >= start &&
        !__builtin_mul_overflow(now - start, 12ULL, &latency) && now - start < 60000000000ULL;
    CHECK(__func__, !rc && size == sizeof(info) && !(info.flags & 0x800 /* P_TRACED */) && sane,
          "rc=%d bytes=%zu flags=0x%x start=%lld.%06d scaled_age_ns=%llu", rc, size, info.flags,
          (long long)info.sec, info.usec, (unsigned long long)latency);
}
