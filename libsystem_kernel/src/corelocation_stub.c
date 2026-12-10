/*
 * corelocation_stub.c - CoreLocation & background-GPS compatibility layer.
 *
 * 23G90 CoreLocation.framework findings:
 *   - -[CLLocationManager setAllowsBackgroundLocationUpdates:] (0x19ca98954)
 *     and -[CLLocationManager setPausesLocationUpdatesAutomatically:]
 *     (0x19ca985ac) assert UIBackgroundModes=("location") and client state
 *     via NSAssertionHandler, throwing NSInternalInconsistencyException.
 *   - locationServicesEnabled, authorizationStatus, accuracyAuthorization,
 *     location, and monitoredRegions call com.apple.locationd.synchronous.
 *   - requestWhenInUseAuthorization, requestAlwaysAuthorization,
 *     startUpdatingLocation, requestLocation, and region/heading methods call
 *     com.apple.locationd.registration.
 *
 * Hooking CLLocationManager dynamically via method_setImplementation prevents
 * assertions and deadlocks while keeping per-app authorization persistence in
 * <home>/Library/Preferences/ioswine-location-status.txt (mode 0600) and
 * honest no-fix behavior (nil location; kCLErrorLocationUnknown on single-shot
 * requestLocation).
 *
 * Freestanding C11, no libc, no malloc, no __thread. No function-pointer
 * tables in static data. No em dashes are used in this file.
 */
#include "corelocation_stub.h"
#include "lsk_klock.h"

#ifdef CL_HOST_TEST
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#include "tcc_hooks.h"
#else
#include "container.h"
#include "linux.h"
#include "tcc_hooks.h"
extern const char *lsk_getenv(const char *name);

typedef struct {
    uint64_t st_dev;
    uint64_t st_ino;
    uint32_t st_mode;
    uint32_t st_nlink;
    uint32_t st_uid;
    uint32_t st_gid;
    uint64_t st_rdev;
    uint64_t __pad1;
    int64_t  st_size;
    int32_t  st_blksize;
    int32_t  __pad2;
    int64_t  st_blocks;
    int64_t  st_atime_sec;
    uint64_t st_atime_nsec;
    int64_t  st_mtime_sec;
    uint64_t st_mtime_nsec;
    int64_t  st_ctime_sec;
    uint64_t st_ctime_nsec;
    uint32_t __unused4;
    uint32_t __unused5;
} cl_stat_t;
_Static_assert(sizeof(cl_stat_t) == 128, "arm64 Linux struct stat size");

#define CL_SYS_FLOCK    32
#define CL_O_CREAT      0100
#define CL_O_EXCL       0200
#define CL_O_NONBLOCK   04000
#define CL_O_DIRECTORY  040000
#define CL_O_NOFOLLOW   0100000
#define CL_O_CLOEXEC    02000000
#define CL_LOCK_EX      2
#endif

/* dyld4::gAPIs in libdyld (__TPRO_CONST), pinned 23G90 cache. */
#define CL_GAPIS_ADDR     0x1ec954040ULL
#define CL_GAPIS_OBJ_DISC 0x63faULL
#define CL_SLOT_DLSYM     16ULL
#define CL_DIV_DLSYM      0x839dULL

#define CL_STATUS_FILE_MAX  128u
#define CL_STATUS_FILENAME  "ioswine-location-status.txt"
#define CL_STATUS_TMPNAME   "ioswine-location-status.tmp"
#define CL_MAX_INSTANCES    64u

typedef struct {
    void *obj;
    uint8_t allows_bg;
    uint8_t pauses_auto;
    uint8_t shows_bg_ind;
    uint8_t updating;
    uint32_t seq;
} cl_instance_state_t;

/* Resolved runtime symbols (individual statics, no function tables). */
static void *(*cl_p_objc_getClass)(const char *name);
static void *(*cl_p_sel_registerName)(const char *name);
static void *(*cl_p_class_getClassMethod)(void *cls, void *sel);
static void *(*cl_p_class_getInstanceMethod)(void *cls, void *sel);
static void *(*cl_p_method_setImplementation)(void *method, void *imp);
static void *cl_p_objc_msgSend;

static void (*cl_p_dispatch_async_f)(void *queue, void *ctx, void (*work)(void *));
static void *cl_dispatch_main_q;
static void *(*cl_p_pool_push)(void);
static void (*cl_p_pool_pop)(void *pool);
static void (*cl_p_objc_addLoadImageFunc)(void (*func)(const void *mh));
static void (*cl_orig_setDelegate)(void *self, void *sel, void *delegate);

static int g_cl_syms_resolved;
static unsigned g_cl_hooks;
static unsigned g_cl_hooks_pub;
static unsigned g_cl_extra_hooks;
static int g_cl_load_watcher_registered;
static int g_cl_in_register;
static int g_cl_reinstall_queued;
static volatile int g_cl_installing;

static volatile int g_cl_lock;
static int g_cl_loaded;
static int32_t g_cl_status = CL_AUTH_NOT_DETERMINED;
static cl_instance_state_t g_cl_instances[CL_MAX_INSTANCES];
static uint32_t g_cl_instance_seq;

#ifdef CL_HOST_TEST
static const cl_ops_t *g_cl_ops;
#endif

/* ------------------------------------------------------------------ */
/* Freestanding string helpers & spinlock                              */
/* ------------------------------------------------------------------ */

static size_t cl_strlen(const char *s) {
    size_t n = 0;
    if (!s) return 0;
    while (s[n]) n++;
    return n;
}

static void cl_memcpy(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0; i < n; i++) d[i] = s[i];
}

static char cl_lower(char c) {
    return (c >= 'A' && c <= 'Z') ? (char)(c + ('a' - 'A')) : c;
}

static int cl_streq(const char *a, const char *b) {
    if (!a || !b) return 0;
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

static int cl_streq_ci(const char *a, const char *b) {
    if (!a || !b) return 0;
    while (*a && cl_lower(*a) == cl_lower(*b)) {
        a++;
        b++;
    }
    return cl_lower(*a) == cl_lower(*b);
}

static int cl_streq1(const char *s, char c) {
    return s != NULL && s[0] == c && s[1] == '\0';
}

static int cl_is_space(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

static int cl_ends_with(const char *s, size_t slen, const char *suffix) {
    size_t suflen = cl_strlen(suffix);
    if (slen < suflen) return 0;
    for (size_t i = 0; i < suflen; i++) {
        if (s[slen - suflen + i] != suffix[i]) return 0;
    }
    return 1;
}

static void cl_yield(void) {
#ifdef CL_HOST_TEST
    sched_yield();
#elif defined(__aarch64__)
    (void)sys0(SYS_sched_yield);
#endif
}

static void cl_lock(void) {
    lsk_kenter();
    while (__atomic_exchange_n(&g_cl_lock, 1, __ATOMIC_ACQUIRE)) {
        cl_yield();
    }
}

static void cl_unlock(void) {
    __atomic_store_n(&g_cl_lock, 0, __ATOMIC_RELEASE);
    lsk_kexit();
}

/* ------------------------------------------------------------------ */
/* Platform glue                                                       */
/* ------------------------------------------------------------------ */

static void cl_log(const char *s) {
    size_t n = cl_strlen(s);
    if (n == 0) return;
#ifdef CL_HOST_TEST
    if (g_cl_ops && g_cl_ops->log_fn) g_cl_ops->log_fn(s, n);
#elif defined(__aarch64__)
    (void)sys_write(2, s, n);
#endif
}

static const char *cl_getenv(const char *name) {
    if (!name) return NULL;
#ifdef CL_HOST_TEST
    if (g_cl_ops && g_cl_ops->getenv_fn) return g_cl_ops->getenv_fn(name);
    return NULL;
#elif defined(__aarch64__)
    return lsk_getenv(name);
#else
    return NULL;
#endif
}

static void *cl_sign_fn(void *p) {
    if (!p) return NULL;
#if defined(__aarch64__) && !defined(CL_HOST_TEST)
    uint64_t v = (uint64_t)p;
    __asm__ volatile(
        "xpaci %0\n"
        "paciza %0\n"
        : "+r"(v)
    );
    return (void *)v;
#else
    return p;
#endif
}

#if defined(__aarch64__) && !defined(CL_HOST_TEST)
static __attribute__((noinline)) void *cl_gapis_call2(uint64_t slot, uint64_t div,
                                                      uint64_t arg1, uint64_t arg2) {
    uint64_t obj = *(volatile uint64_t *)CL_GAPIS_ADDR;
    uint64_t vt;
    uint64_t obj_div;
    uint64_t slot_addr;
    uint64_t fn;
    uint64_t fn_div;
    if (!obj) return NULL;
    vt = *(volatile uint64_t *)obj;
    obj_div = (obj & 0x0000ffffffffffffULL) | (CL_GAPIS_OBJ_DISC << 48);
    __asm__ volatile("autda %0, %1" : "+r"(vt) : "r"(obj_div));
    slot_addr = vt + slot * 8ULL;
    fn = *(volatile uint64_t *)slot_addr;
    fn_div = (slot_addr & 0x0000ffffffffffffULL) | (div << 48);

    register uint64_t x0 __asm__("x0") = obj;
    register uint64_t x1 __asm__("x1") = arg1;
    register uint64_t x2 __asm__("x2") = arg2;
    register uint64_t x16 __asm__("x16") = fn;
    register uint64_t x17 __asm__("x17") = fn_div;
    __asm__ volatile(
        "blraa x16, x17"
        : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x16), "+r"(x17)
        :
        : "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11",
          "x12", "x13", "x14", "x15", "x30",
          "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7",
          "v16", "v17", "v18", "v19", "v20", "v21", "v22", "v23",
          "v24", "v25", "v26", "v27", "v28", "v29", "v30", "v31",
          "cc", "memory"
    );
    return (void *)x0;
}
#endif

static void *cl_dlsym(const char *name) {
    if (!name) return NULL;
#ifdef CL_HOST_TEST
    if (g_cl_ops && g_cl_ops->dlsym_fn) return g_cl_ops->dlsym_fn(name);
    return NULL;
#elif defined(__aarch64__)
    return cl_gapis_call2(CL_SLOT_DLSYM, CL_DIV_DLSYM,
                          (uint64_t)(intptr_t)-2 /* RTLD_DEFAULT */, (uint64_t)name);
#else
    return NULL;
#endif
}

static const char *cl_home_dir(void) {
#ifdef CL_HOST_TEST
    if (g_cl_ops && g_cl_ops->home_dir_fn) return g_cl_ops->home_dir_fn();
    return NULL;
#else
    const char *home = container_home();
    if (!home) {
        (void)container_setup();
        home = container_home();
    }
    if (!home || home[0] != '/' || !home[1]) return NULL;
    if ((cl_streq(home, CONTAINER_HOME_MOBILE) || cl_streq(home, CONTAINER_HOME_ROOT)) &&
        !cl_getenv(CONTAINER_ENV_FIXED_HOME) && !cl_getenv(CONTAINER_ENV_HOME)) {
        return NULL;
    }
    return home;
#endif
}

/* ------------------------------------------------------------------ */
/* Status codec & per-app persistence                                  */
/* ------------------------------------------------------------------ */

static int cl_parse_status_token(const char *tok, int32_t *out) {
    if (!tok || !tok[0] || !out) return 0;
    if (cl_streq(tok, "0") || cl_streq_ci(tok, "not_determined") ||
        cl_streq_ci(tok, "notdetermined")) {
        *out = CL_AUTH_NOT_DETERMINED;
        return 1;
    }
    if (cl_streq(tok, "1") || cl_streq_ci(tok, "restricted")) {
        *out = CL_AUTH_RESTRICTED;
        return 1;
    }
    if (cl_streq(tok, "2") || cl_streq_ci(tok, "denied") || cl_streq_ci(tok, "deny")) {
        *out = CL_AUTH_DENIED;
        return 1;
    }
    if (cl_streq(tok, "3") || cl_streq_ci(tok, "always") ||
        cl_streq_ci(tok, "authorized_always") || cl_streq_ci(tok, "authorizedalways")) {
        *out = CL_AUTH_AUTHORIZED_ALWAYS;
        return 1;
    }
    if (cl_streq(tok, "4") || cl_streq_ci(tok, "when_in_use") ||
        cl_streq_ci(tok, "wheninuse") || cl_streq_ci(tok, "authorized_when_in_use") ||
        cl_streq_ci(tok, "authorizedwheninuse")) {
        *out = CL_AUTH_AUTHORIZED_WHENINUSE;
        return 1;
    }
    return 0;
}

int corelocation_parse_status_file(const char *buf, size_t len, int32_t *status_out) {
    int got = 0;
    int32_t st = CL_AUTH_NOT_DETERMINED;
    size_t i = 0;
    if (!buf || len == 0 || len > CL_STATUS_FILE_MAX || !status_out) return 0;
    while (i < len) {
        size_t start = i;
        while (i < len && buf[i] != '\n' && buf[i] != '\r') {
            if (buf[i] == '\0') return 0;
            i++;
        }
        size_t end = i;
        while (i < len && (buf[i] == '\n' || buf[i] == '\r')) i++;
        while (start < end && cl_is_space(buf[start])) start++;
        while (end > start && cl_is_space(buf[end - 1])) end--;
        if (start == end || buf[start] == '#') continue;

        char line[64];
        size_t llen = end - start;
        if (llen >= sizeof(line)) continue;
        cl_memcpy(line, buf + start, llen);
        line[llen] = '\0';

        size_t eq = 0;
        while (eq < llen && line[eq] != '=') eq++;
        if (eq < llen) {
            line[eq] = '\0';
            const char *k = line;
            const char *v = line + eq + 1;
            while (*v && cl_is_space(*v)) v++;
            if (cl_streq_ci(k, "status") && cl_parse_status_token(v, &st)) got = 1;
        } else {
            if (cl_parse_status_token(line, &st)) got = 1;
        }
    }
    if (!got) return 0;
    *status_out = st;
    return 1;
}

int corelocation_format_status_file(int32_t status, char *out, size_t cap, size_t *len_out) {
    if (!out || cap < 10 || status < CL_AUTH_NOT_DETERMINED || status > CL_AUTH_AUTHORIZED_WHENINUSE) {
        return 0;
    }
    const char prefix[] = "status=";
    cl_memcpy(out, prefix, 7);
    out[7] = (char)('0' + status);
    out[8] = '\n';
    out[9] = '\0';
    if (len_out) *len_out = 9;
    return 1;
}

static int cl_fs_open_dir(int parent, const char *name, int create) {
#ifdef CL_HOST_TEST
    if (create) {
        if (mkdirat(parent, name, 0700) < 0 && errno != EEXIST) return -1;
    }
    return openat(parent, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
#else
    if (create) {
        long rc = sys3(SYS_mkdirat, parent, name, 0700);
        if (rc < 0 && rc != -17 /* EEXIST */) return -1;
        if (rc == 0) (void)sys1(SYS_fsync, parent);
    }
    return (int)sys4(SYS_openat, parent, name,
                     O_RDONLY | CL_O_DIRECTORY | CL_O_NOFOLLOW | CL_O_CLOEXEC, 0);
#endif
}

static void cl_fs_close(int fd) {
    if (fd < 0) return;
#ifdef CL_HOST_TEST
    (void)close(fd);
#else
    (void)sys1(SYS_close, fd);
#endif
}

static int cl_open_prefs_dir(int create) {
    const char *home = cl_home_dir();
    if (!home || home[0] != '/' || !home[1]) return -1;
    int root = cl_fs_open_dir(AT_FDCWD, home, 0);
    if (root < 0) return -1;
    int lib = cl_fs_open_dir(root, "Library", create);
    cl_fs_close(root);
    if (lib < 0) return -1;
    int prefs = cl_fs_open_dir(lib, "Preferences", create);
    cl_fs_close(lib);
    return prefs;
}

static int cl_store_load(int32_t *status_out) {
    int dir = cl_open_prefs_dir(0);
    if (dir < 0) return 0;

    int fd;
#ifdef CL_HOST_TEST
    fd = openat(dir, CL_STATUS_FILENAME, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
#else
    fd = (int)sys4(SYS_openat, dir, CL_STATUS_FILENAME,
                   O_RDONLY | CL_O_NOFOLLOW | CL_O_CLOEXEC | CL_O_NONBLOCK, 0);
#endif
    cl_fs_close(dir);
    if (fd < 0) return 0;

    char buf[CL_STATUS_FILE_MAX];
    size_t total = 0;
    int ok = 0;

#ifdef CL_HOST_TEST
    struct stat st;
    if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_nlink == 1 &&
        (st.st_mode & 0002) == 0 && st.st_size > 0 && (uint64_t)st.st_size <= sizeof(buf)) {
        size_t need = (size_t)st.st_size;
        while (total < need) {
            ssize_t n = read(fd, buf + total, need - total);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) break;
            total += (size_t)n;
        }
        if (total == need) ok = corelocation_parse_status_file(buf, total, status_out);
    }
#else
    cl_stat_t st;
    if (sys2(SYS_fstat, fd, &st) == 0 && (st.st_mode & 0170000u) == 0100000u &&
        st.st_nlink == 1 && (st.st_mode & 0002u) == 0 &&
        st.st_size > 0 && (uint64_t)st.st_size <= sizeof(buf)) {
        size_t need = (size_t)st.st_size;
        while (total < need) {
            long n = sys3(SYS_read, fd, buf + total, need - total);
            if (n == -4 /* EINTR */) continue;
            if (n <= 0) break;
            total += (size_t)n;
        }
        if (total == need) ok = corelocation_parse_status_file(buf, total, status_out);
    }
#endif
    cl_fs_close(fd);
    return ok;
}

static int cl_store_save(int32_t status) {
    char buf[32];
    size_t len = 0;
    if (!corelocation_format_status_file(status, buf, sizeof(buf), &len)) return 0;

    int dir = cl_open_prefs_dir(1);
    if (dir < 0) return 0;

    int ok = 0;
#ifdef CL_HOST_TEST
    while (flock(dir, LOCK_EX) < 0) {
        if (errno != EINTR) goto done;
    }
    if (unlinkat(dir, CL_STATUS_TMPNAME, 0) < 0 && errno != ENOENT) goto done;
    {
        int fd = openat(dir, CL_STATUS_TMPNAME,
                        O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd < 0) goto done;
        int wr_ok = (fchmod(fd, 0600) == 0);
        size_t off = 0;
        while (wr_ok && off < len) {
            ssize_t n = write(fd, buf + off, len - off);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) wr_ok = 0;
            else off += (size_t)n;
        }
        if (wr_ok && fsync(fd) != 0) wr_ok = 0;
        if (close(fd) != 0) wr_ok = 0;
        if (wr_ok && renameat(dir, CL_STATUS_TMPNAME, dir, CL_STATUS_FILENAME) == 0) {
            (void)fsync(dir);
            ok = 1;
        } else {
            (void)unlinkat(dir, CL_STATUS_TMPNAME, 0);
        }
    }
#else
    {
        long lk;
        do { lk = sys2(CL_SYS_FLOCK, dir, CL_LOCK_EX); } while (lk == -4 /* EINTR */);
        if (lk < 0) goto done;
        long ul = sys3(SYS_unlinkat, dir, CL_STATUS_TMPNAME, 0);
        if (ul < 0 && ul != -2 /* ENOENT */) goto done;
        int fd = (int)sys4(SYS_openat, dir, CL_STATUS_TMPNAME,
                           O_WRONLY | CL_O_CREAT | CL_O_EXCL | CL_O_NOFOLLOW | CL_O_CLOEXEC,
                           0600);
        if (fd < 0) goto done;
        long rc = sys2(SYS_fchmod, fd, 0600);
        size_t off = 0;
        while (rc == 0 && off < len) {
            long n = sys3(SYS_write, fd, buf + off, len - off);
            if (n == -4 /* EINTR */) continue;
            if (n <= 0) rc = -1;
            else off += (size_t)n;
        }
        if (rc == 0) rc = sys1(SYS_fsync, fd);
        if (sys1(SYS_close, fd) < 0) rc = -1;
        if (rc == 0 && sys4(SYS_renameat, dir, CL_STATUS_TMPNAME, dir, CL_STATUS_FILENAME) == 0) {
            (void)sys1(SYS_fsync, dir);
            ok = 1;
        } else {
            (void)sys3(SYS_unlinkat, dir, CL_STATUS_TMPNAME, 0);
        }
    }
#endif
done:
    cl_fs_close(dir);
    return ok;
}

/* ------------------------------------------------------------------ */
/* Objective-C message helpers                                         */
/* ------------------------------------------------------------------ */

static void *cl_sel(const char *name) {
    return (cl_p_sel_registerName && name) ? cl_p_sel_registerName(name) : NULL;
}

static void *cl_cls(const char *name) {
    return (cl_p_objc_getClass && name) ? cl_p_objc_getClass(name) : NULL;
}

static int cl_responds(void *obj, void *sel) {
    void *rsel;
    if (!obj || !sel || !cl_p_objc_msgSend) return 0;
    rsel = cl_sel("respondsToSelector:");
    if (!rsel) return 0;
    return ((uint8_t (*)(void *, void *, void *))cl_p_objc_msgSend)(obj, rsel, sel) ? 1 : 0;
}

static void *cl_msg_id(void *obj, void *sel) {
    if (!obj || !sel || !cl_p_objc_msgSend) return NULL;
    return ((void *(*)(void *, void *))cl_p_objc_msgSend)(obj, sel);
}

static void cl_msg_void(void *obj, void *sel) {
    if (!obj || !sel || !cl_p_objc_msgSend) return;
    ((void (*)(void *, void *))cl_p_objc_msgSend)(obj, sel);
}

static void cl_msg_void_id(void *obj, void *sel, void *a1) {
    if (!obj || !sel || !cl_p_objc_msgSend) return;
    ((void (*)(void *, void *, void *))cl_p_objc_msgSend)(obj, sel, a1);
}

static void cl_msg_void_id_i32(void *obj, void *sel, void *a1, int32_t a2) {
    if (!obj || !sel || !cl_p_objc_msgSend) return;
    ((void (*)(void *, void *, void *, int32_t))cl_p_objc_msgSend)(obj, sel, a1, a2);
}

static void cl_msg_void_id_id(void *obj, void *sel, void *a1, void *a2) {
    if (!obj || !sel || !cl_p_objc_msgSend) return;
    ((void (*)(void *, void *, void *, void *))cl_p_objc_msgSend)(obj, sel, a1, a2);
}

static void *cl_nsstring(const char *utf8) {
    void *cls = cl_cls("NSString");
    void *sel = cl_sel("stringWithUTF8String:");
    if (!cls || !sel || !utf8 || !cl_p_objc_msgSend) return NULL;
    return ((void *(*)(void *, void *, const char *))cl_p_objc_msgSend)(cls, sel, utf8);
}

static void *cl_retain(void *obj) {
    void *sel = cl_sel("retain");
    if (!obj || !sel) return obj;
    return cl_msg_id(obj, sel);
}

static void cl_release(void *obj) {
    void *sel = cl_sel("release");
    if (!obj || !sel) return;
    cl_msg_void(obj, sel);
}

/* ------------------------------------------------------------------ */
/* Per-instance state table & authorization state                      */
/* ------------------------------------------------------------------ */

static cl_instance_state_t *cl_find_or_alloc_locked(void *obj, int create) {
    cl_instance_state_t *empty = NULL;
    cl_instance_state_t *oldest = NULL;
    if (!obj) return NULL;
    for (unsigned i = 0; i < CL_MAX_INSTANCES; i++) {
        if (g_cl_instances[i].obj == obj) {
            g_cl_instances[i].seq = ++g_cl_instance_seq;
            return &g_cl_instances[i];
        }
        if (!g_cl_instances[i].obj && !empty) {
            empty = &g_cl_instances[i];
        }
        if (!oldest || g_cl_instances[i].seq < oldest->seq) {
            oldest = &g_cl_instances[i];
        }
    }
    if (!create) return NULL;
    cl_instance_state_t *slot = empty ? empty : oldest;
    slot->obj = obj;
    slot->allows_bg = 0;
    slot->pauses_auto = 1; /* Apple default: YES */
    slot->shows_bg_ind = 0;
    slot->updating = 0;
    slot->seq = ++g_cl_instance_seq;
    return slot;
}

static void cl_ensure_loaded(void) {
    int already;
    cl_lock();
    already = g_cl_loaded;
    cl_unlock();
    /* A status query during framework startup may precede the launcher home.
     * Do not turn a temporarily unavailable container into a cached first launch. */
    if (already || !cl_home_dir()) return;

    int32_t disk_status = CL_AUTH_NOT_DETERMINED;
    int found = cl_store_load(&disk_status);

    cl_lock();
    if (!g_cl_loaded) {
        if (found) g_cl_status = disk_status;
        g_cl_loaded = 1;
    }
    cl_unlock();
}

static int32_t cl_get_effective_status(void) {
    const char *env = cl_getenv("IOSWINE_LOCATION_STATUS");
    int32_t env_st = CL_AUTH_NOT_DETERMINED;
    if (env && cl_parse_status_token(env, &env_st)) {
        return env_st;
    }
    cl_ensure_loaded();
    cl_lock();
    int32_t st = g_cl_status;
    cl_unlock();
    return st;
}

static void cl_notify_auth_async_cb(void *ctx) {
    void *mgr = ctx;
    if (!mgr) return;
    void *pool = cl_p_pool_push ? cl_p_pool_push() : NULL;
    void *sel_delegate = cl_sel("delegate");
    void *delegate = (sel_delegate && cl_responds(mgr, sel_delegate))
                         ? cl_msg_id(mgr, sel_delegate)
                         : NULL;
    if (delegate) {
        delegate = cl_retain(delegate);
        int32_t st = cl_get_effective_status();
        void *sel_modern = cl_sel("locationManagerDidChangeAuthorization:");
        void *sel_legacy = cl_sel("locationManager:didChangeAuthorizationStatus:");
        if (sel_modern && cl_responds(delegate, sel_modern)) {
            cl_msg_void_id(delegate, sel_modern, mgr);
        } else if (sel_legacy && cl_responds(delegate, sel_legacy)) {
            cl_msg_void_id_i32(delegate, sel_legacy, mgr, st);
        }
        cl_release(delegate);
    }
    cl_release(mgr);
    if (cl_p_pool_pop && pool) cl_p_pool_pop(pool);
}

static void cl_schedule_auth_callback(void *mgr) {
    if (!mgr) return;
    if (cl_p_dispatch_async_f && cl_dispatch_main_q) {
        void *retained = cl_retain(mgr);
        cl_p_dispatch_async_f(cl_dispatch_main_q, retained,
                              (void (*)(void *))cl_sign_fn((void *)cl_notify_auth_async_cb));
    }
    /* No synchronous fallback (W13 L1): install requires dispatch_async_f. */
}

static void cl_notify_no_fix_async_cb(void *ctx) {
    void *mgr = ctx;
    if (!mgr) return;
    void *pool = cl_p_pool_push ? cl_p_pool_push() : NULL;
    void *sel_delegate = cl_sel("delegate");
    void *delegate = (sel_delegate && cl_responds(mgr, sel_delegate))
                         ? cl_msg_id(mgr, sel_delegate)
                         : NULL;
    void *sel_fail = cl_sel("locationManager:didFailWithError:");
    /* The delegate is weak in CoreLocation: hold it for the whole hop. */
    if (delegate) delegate = cl_retain(delegate);
    if (delegate && sel_fail && cl_responds(delegate, sel_fail)) {
        void *err_cls = cl_cls("NSError");
        void *sel_err = cl_sel("errorWithDomain:code:userInfo:");
        void *domain = cl_nsstring("kCLErrorDomain");
        if (err_cls && sel_err && domain && cl_p_objc_msgSend) {
            void *err = ((void *(*)(void *, void *, void *, int64_t, void *))cl_p_objc_msgSend)(
                err_cls, sel_err, domain, (int64_t)CL_ERROR_LOCATION_UNKNOWN, NULL);
            if (err) {
                cl_msg_void_id_id(delegate, sel_fail, mgr, err);
            }
        }
    }
    if (delegate) cl_release(delegate);
    cl_release(mgr);
    if (cl_p_pool_pop && pool) cl_p_pool_pop(pool);
}

/* ------------------------------------------------------------------ */
/* Hook implementations                                                */
/* ------------------------------------------------------------------ */

static uint8_t cl_hook_locationServicesEnabled(void *self, void *sel) {
    (void)self;
    (void)sel;
    return 1;
}

static int32_t cl_hook_authorizationStatus(void *self, void *sel) {
    (void)self;
    (void)sel;
    return cl_get_effective_status();
}

static int64_t cl_hook_accuracyAuthorization(void *self, void *sel) {
    (void)self;
    (void)sel;
    return CL_ACCURACY_FULL;
}

static void cl_hook_setAllowsBackgroundLocationUpdates(void *self, void *sel, uint8_t value) {
    (void)sel;
    cl_lock();
    cl_instance_state_t *s = cl_find_or_alloc_locked(self, 1);
    if (s) s->allows_bg = value ? 1u : 0u;
    cl_unlock();
}

static uint8_t cl_hook_allowsBackgroundLocationUpdates(void *self, void *sel) {
    (void)sel;
    uint8_t val = 0;
    cl_lock();
    cl_instance_state_t *s = cl_find_or_alloc_locked(self, 0);
    if (s) val = s->allows_bg;
    cl_unlock();
    return val;
}

static void cl_hook_setPausesLocationUpdatesAutomatically(void *self, void *sel, uint8_t value) {
    (void)sel;
    cl_lock();
    cl_instance_state_t *s = cl_find_or_alloc_locked(self, 1);
    if (s) s->pauses_auto = value ? 1u : 0u;
    cl_unlock();
}

static uint8_t cl_hook_pausesLocationUpdatesAutomatically(void *self, void *sel) {
    (void)sel;
    uint8_t val = 1;
    cl_lock();
    cl_instance_state_t *s = cl_find_or_alloc_locked(self, 0);
    if (s) val = s->pauses_auto;
    cl_unlock();
    return val;
}

static void cl_hook_setShowsBackgroundLocationIndicator(void *self, void *sel, uint8_t value) {
    (void)sel;
    cl_lock();
    cl_instance_state_t *s = cl_find_or_alloc_locked(self, 1);
    if (s) s->shows_bg_ind = value ? 1u : 0u;
    cl_unlock();
}

static uint8_t cl_hook_showsBackgroundLocationIndicator(void *self, void *sel) {
    (void)sel;
    uint8_t val = 0;
    cl_lock();
    cl_instance_state_t *s = cl_find_or_alloc_locked(self, 0);
    if (s) val = s->shows_bg_ind;
    cl_unlock();
    return val;
}

/* Shared native permission prompt (tcc_hooks.c). Host tests may supply
 * their own definition; otherwise the headless path is used. */
#ifdef CL_HOST_TEST
extern int tcc_prompt_user_async(int kind, tcc_prompt_done_fn done, void *ctx) __attribute__((weak));
#define CL_PROMPT_AVAILABLE() (tcc_prompt_user_async != NULL)
#else
#define CL_PROMPT_AVAILABLE() 1
#endif

/* The pending target (WhenInUse / Always) rides in the low bit of the
 * retained manager pointer, which is at least 8-byte aligned. */
static void cl_prompt_done(void *ctx, int choice) {
    void *self = (void *)((uintptr_t)ctx & ~(uintptr_t)7);
    int32_t target = ((uintptr_t)ctx & 1u) ? CL_AUTH_AUTHORIZED_ALWAYS : CL_AUTH_AUTHORIZED_WHENINUSE;
    int32_t next = CL_AUTH_NOT_DETERMINED;
    int persist = 0;

    if (choice == TCC_CHOICE_DENY) next = CL_AUTH_DENIED;
    else if (choice == TCC_CHOICE_ALLOW || choice == TCC_CHOICE_ONCE) next = target;
    else next = target; /* no alert possible: previous headless behavior */

    cl_lock();
    if (g_cl_status == CL_AUTH_NOT_DETERMINED) {
        g_cl_status = next;
        g_cl_loaded = 1;
        /* "Allow Once" is a temporary grant: never written to disk. */
        persist = choice != TCC_CHOICE_ONCE;
    } else {
        next = g_cl_status;
    }
    cl_unlock();
    if (persist) (void)cl_store_save(next);
    cl_schedule_auth_callback(self);
    cl_release(self);
}

static void cl_request_auth_common(void *self, int32_t target_status) {
    const char *env = cl_getenv("IOSWINE_LOCATION_STATUS");
    int32_t env_st = CL_AUTH_NOT_DETERMINED;
    if (env && cl_parse_status_token(env, &env_st)) {
        cl_schedule_auth_callback(self);
        return;
    }

    cl_ensure_loaded();
    int persist = 0;
    int32_t next = target_status;

    if (self && CL_PROMPT_AVAILABLE() && (((uintptr_t)self) & 7u) == 0) {
        int undetermined;
        cl_lock();
        undetermined = g_cl_status == CL_AUTH_NOT_DETERMINED;
        cl_unlock();
        if (undetermined) {
            void *retained = cl_retain(self);
            uintptr_t tagged = (uintptr_t)retained |
                               (target_status == CL_AUTH_AUTHORIZED_ALWAYS ? 1u : 0u);
            if (retained && tcc_prompt_user_async(TCC_PROMPT_LOCATION, cl_prompt_done,
                                                  (void *)tagged) == 0) {
                return;
            }
            cl_release(retained);
        }
    }

    cl_lock();
    if (g_cl_status == CL_AUTH_NOT_DETERMINED ||
        (g_cl_status == CL_AUTH_AUTHORIZED_WHENINUSE && target_status == CL_AUTH_AUTHORIZED_ALWAYS)) {
        g_cl_status = target_status;
        g_cl_loaded = 1;
        persist = 1;
    } else {
        next = g_cl_status;
    }
    cl_unlock();

    if (persist) {
        (void)cl_store_save(next);
    }
    /* Always schedule the async delegate callback even when status was already
     * determined (for example, when an onboarding screen requests WhenInUse
     * after startup already triggered authorization). */
    cl_schedule_auth_callback(self);
}

static void cl_hook_setDelegate(void *self, void *sel, void *delegate) {
    if (cl_orig_setDelegate) {
        cl_orig_setDelegate(self, sel, delegate);
    }
    if (delegate) {
        cl_schedule_auth_callback(self);
    }
}

static uint8_t cl_hook_isAuthorizedForWidgetUpdates(void *self, void *sel) {
    (void)self;
    (void)sel;
    return 0;
}

static void cl_hook_requestWhenInUseAuthorization(void *self, void *sel) {
    (void)sel;
    cl_request_auth_common(self, CL_AUTH_AUTHORIZED_WHENINUSE);
}

static void cl_hook_requestAlwaysAuthorization(void *self, void *sel) {
    (void)sel;
    cl_request_auth_common(self, CL_AUTH_AUTHORIZED_ALWAYS);
}

static void cl_hook_startUpdatingLocation(void *self, void *sel) {
    (void)sel;
    cl_lock();
    cl_instance_state_t *s = cl_find_or_alloc_locked(self, 1);
    if (s) s->updating = 1;
    cl_unlock();
}

static void cl_hook_stopUpdatingLocation(void *self, void *sel) {
    (void)sel;
    cl_lock();
    cl_instance_state_t *s = cl_find_or_alloc_locked(self, 0);
    if (s) s->updating = 0;
    cl_unlock();
}

static void cl_hook_requestLocation(void *self, void *sel) {
    (void)sel;
    if (!self) return;
    if (cl_p_dispatch_async_f && cl_dispatch_main_q) {
        void *retained = cl_retain(self);
        cl_p_dispatch_async_f(cl_dispatch_main_q, retained,
                              (void (*)(void *))cl_sign_fn((void *)cl_notify_no_fix_async_cb));
    }
}

static void cl_hook_noop_void(void *self, void *sel) {
    (void)self;
    (void)sel;
}

static void cl_hook_noop_region(void *self, void *sel, void *region) {
    (void)self;
    (void)sel;
    (void)region;
}

static void *cl_hook_location(void *self, void *sel) {
    (void)self;
    (void)sel;
    return NULL;
}

static void *cl_hook_monitoredRegions(void *self, void *sel) {
    (void)self;
    (void)sel;
    void *set_cls = cl_cls("NSSet");
    void *set_sel = cl_sel("set");
    if (!set_cls || !set_sel) return NULL;
    return cl_msg_id(set_cls, set_sel);
}

/* ------------------------------------------------------------------ */
/* Lazy image-load watcher                                             */
/* ------------------------------------------------------------------ */

static int cl_mh_is_corelocation(const void *mh) {
    const uint8_t *base = (const uint8_t *)mh;
    if (!base || (((uintptr_t)base) & 3u) != 0) return 0;

    uint32_t magic, ncmds, sizeofcmds;
    cl_memcpy(&magic, base, 4);
    if (magic != 0xfeedfacfu /* MH_MAGIC_64 */) return 0;
    cl_memcpy(&ncmds, base + 16, 4);
    cl_memcpy(&sizeofcmds, base + 20, 4);
    if (ncmds == 0 || ncmds > 512u || sizeofcmds < 8u || sizeofcmds > 131072u) return 0;

    uint32_t off = 32u;
    uint32_t limit = 32u + sizeofcmds;
    for (uint32_t i = 0; i < ncmds; i++) {
        uint32_t cmd, cmdsize;
        if (off + 8u > limit) break;
        cl_memcpy(&cmd, base + off, 4);
        cl_memcpy(&cmdsize, base + off + 4, 4);
        if (cmdsize < 8u || (cmdsize & 3u) != 0 || cmdsize > limit - off) break;
        if (cmd == 0x0du /* LC_ID_DYLIB */ && cmdsize >= 24u) {
            uint32_t name_off;
            cl_memcpy(&name_off, base + off + 8, 4);
            if (name_off >= 24u && name_off < cmdsize) {
                const char *name = (const char *)(base + off + name_off);
                size_t max_len = (size_t)(cmdsize - name_off);
                size_t nlen = 0;
                while (nlen < max_len && name[nlen] != '\0') nlen++;
                if (cl_ends_with(name, nlen, "/CoreLocation")) return 1;
            }
            return 0;
        }
        off += cmdsize;
    }
    return 0;
}

static void cl_async_reinstall_cb(void *ctx) {
    (void)ctx;
    __atomic_store_n(&g_cl_reinstall_queued, 0, __ATOMIC_RELEASE);
    (void)corelocation_install_hooks();
}

static void cl_on_objc_load_image(const void *mh) {
    if (__atomic_load_n(&g_cl_in_register, __ATOMIC_ACQUIRE)) return;
    if (__atomic_load_n(&g_cl_hooks_pub, __ATOMIC_ACQUIRE) == CL_HOOK_ALL) return;
    if (!cl_mh_is_corelocation(mh)) return;
    if (!cl_p_dispatch_async_f || !cl_dispatch_main_q) return;
    if (__atomic_exchange_n(&g_cl_reinstall_queued, 1, __ATOMIC_ACQ_REL) == 0) {
        cl_p_dispatch_async_f(cl_dispatch_main_q, NULL,
                              (void (*)(void *))cl_sign_fn((void *)cl_async_reinstall_cb));
    }
}

/* ------------------------------------------------------------------ */
/* Symbol resolution & hook installation                               */
/* ------------------------------------------------------------------ */

static int cl_ensure_syms_locked(void) {
    if (g_cl_syms_resolved) return 0;

    cl_p_objc_getClass = (void *(*)(const char *))cl_sign_fn(cl_dlsym("objc_getClass"));
    cl_p_sel_registerName = (void *(*)(const char *))cl_sign_fn(cl_dlsym("sel_registerName"));
    cl_p_class_getClassMethod = (void *(*)(void *, void *))cl_sign_fn(cl_dlsym("class_getClassMethod"));
    cl_p_class_getInstanceMethod = (void *(*)(void *, void *))cl_sign_fn(cl_dlsym("class_getInstanceMethod"));
    cl_p_method_setImplementation = (void *(*)(void *, void *))cl_sign_fn(cl_dlsym("method_setImplementation"));
    cl_p_objc_msgSend = cl_sign_fn(cl_dlsym("objc_msgSend"));

    if (!cl_p_objc_getClass || !cl_p_sel_registerName ||
        !cl_p_class_getClassMethod || !cl_p_class_getInstanceMethod ||
        !cl_p_method_setImplementation || !cl_p_objc_msgSend) {
        return -1;
    }

    cl_p_dispatch_async_f = (void (*)(void *, void *, void (*)(void *)))
        cl_sign_fn(cl_dlsym("dispatch_async_f"));
    cl_dispatch_main_q = cl_dlsym("_dispatch_main_q");
    cl_p_pool_push = (void *(*)(void))cl_sign_fn(cl_dlsym("objc_autoreleasePoolPush"));
    cl_p_pool_pop = (void (*)(void *))cl_sign_fn(cl_dlsym("objc_autoreleasePoolPop"));
    cl_p_objc_addLoadImageFunc = (void (*)(void (*)(const void *)))
        cl_sign_fn(cl_dlsym("objc_addLoadImageFunc"));

    /* Delegate callbacks must never run in the caller's frame; without
     * libdispatch leave CoreLocation unhooked (W13 L1). */
    if (!cl_p_dispatch_async_f || !cl_dispatch_main_q) return -1;

    g_cl_syms_resolved = 1;
    return 0;
}

static void cl_swizzle_one(unsigned bit, void *cls, int is_class_method,
                           const char *sel_name, void *imp) {
    if ((g_cl_hooks & bit) || !cls) return;
    void *sel = cl_p_sel_registerName(sel_name);
    if (!sel) return;
    void *m = is_class_method
                  ? cl_p_class_getClassMethod(cls, sel)
                  : cl_p_class_getInstanceMethod(cls, sel);
    if (!m) return;
    if (!cl_p_method_setImplementation(m, cl_sign_fn(imp))) return;
    g_cl_hooks |= bit;
    __atomic_store_n(&g_cl_hooks_pub, g_cl_hooks, __ATOMIC_RELEASE);
}

int corelocation_install_hooks(void) {
    int register_watcher = 0;
    void (*add_load_fn)(void (*)(const void *)) = NULL;
    unsigned before;
    unsigned after;

    if (cl_streq1(cl_getenv("IOSWINE_NO_CORELOCATION"), '1')) {
        cl_log("[corelocation] hooks disabled by IOSWINE_NO_CORELOCATION=1\n");
        return -1;
    }

    if (__atomic_load_n(&g_cl_hooks_pub, __ATOMIC_ACQUIRE) == CL_HOOK_ALL) {
        return 0;
    }
    if (__atomic_exchange_n(&g_cl_installing, 1, __ATOMIC_ACQ_REL) != 0) {
        return __atomic_load_n(&g_cl_hooks_pub, __ATOMIC_ACQUIRE) != 0 ? 0 : -1;
    }

    if (cl_ensure_syms_locked() != 0) {
        __atomic_store_n(&g_cl_installing, 0, __ATOMIC_RELEASE);
        return -1;
    }

    before = g_cl_hooks;
    void *cls = cl_p_objc_getClass("CLLocationManager");
    if (cls) {
        cl_swizzle_one(CL_HOOK_CLS_SERVICES_ENABLED, cls, 1, "locationServicesEnabled",
                       (void *)cl_hook_locationServicesEnabled);
        cl_swizzle_one(CL_HOOK_INST_SERVICES_EN, cls, 0, "locationServicesEnabled",
                       (void *)cl_hook_locationServicesEnabled);
        cl_swizzle_one(CL_HOOK_CLS_AUTH_STATUS, cls, 1, "authorizationStatus",
                       (void *)cl_hook_authorizationStatus);
        cl_swizzle_one(CL_HOOK_INST_AUTH_STATUS, cls, 0, "authorizationStatus",
                       (void *)cl_hook_authorizationStatus);
        cl_swizzle_one(CL_HOOK_ACCURACY_AUTH, cls, 0, "accuracyAuthorization",
                       (void *)cl_hook_accuracyAuthorization);
        cl_swizzle_one(CL_HOOK_SET_ALLOWS_BG, cls, 0, "setAllowsBackgroundLocationUpdates:",
                       (void *)cl_hook_setAllowsBackgroundLocationUpdates);
        cl_swizzle_one(CL_HOOK_GET_ALLOWS_BG, cls, 0, "allowsBackgroundLocationUpdates",
                       (void *)cl_hook_allowsBackgroundLocationUpdates);
        cl_swizzle_one(CL_HOOK_SET_PAUSES, cls, 0, "setPausesLocationUpdatesAutomatically:",
                       (void *)cl_hook_setPausesLocationUpdatesAutomatically);
        cl_swizzle_one(CL_HOOK_GET_PAUSES, cls, 0, "pausesLocationUpdatesAutomatically",
                       (void *)cl_hook_pausesLocationUpdatesAutomatically);
        cl_swizzle_one(CL_HOOK_SET_SHOWS_BG_IND, cls, 0, "setShowsBackgroundLocationIndicator:",
                       (void *)cl_hook_setShowsBackgroundLocationIndicator);
        cl_swizzle_one(CL_HOOK_GET_SHOWS_BG_IND, cls, 0, "showsBackgroundLocationIndicator",
                       (void *)cl_hook_showsBackgroundLocationIndicator);
        cl_swizzle_one(CL_HOOK_REQ_WHEN_IN_USE, cls, 0, "requestWhenInUseAuthorization",
                       (void *)cl_hook_requestWhenInUseAuthorization);
        cl_swizzle_one(CL_HOOK_REQ_ALWAYS, cls, 0, "requestAlwaysAuthorization",
                       (void *)cl_hook_requestAlwaysAuthorization);
        cl_swizzle_one(CL_HOOK_START_LOC, cls, 0, "startUpdatingLocation",
                       (void *)cl_hook_startUpdatingLocation);
        cl_swizzle_one(CL_HOOK_STOP_LOC, cls, 0, "stopUpdatingLocation",
                       (void *)cl_hook_stopUpdatingLocation);
        cl_swizzle_one(CL_HOOK_REQ_LOCATION, cls, 0, "requestLocation",
                       (void *)cl_hook_requestLocation);
        cl_swizzle_one(CL_HOOK_START_SIG, cls, 0, "startMonitoringSignificantLocationChanges",
                       (void *)cl_hook_noop_void);
        cl_swizzle_one(CL_HOOK_STOP_SIG, cls, 0, "stopMonitoringSignificantLocationChanges",
                       (void *)cl_hook_noop_void);
        cl_swizzle_one(CL_HOOK_START_HEADING, cls, 0, "startUpdatingHeading",
                       (void *)cl_hook_noop_void);
        cl_swizzle_one(CL_HOOK_STOP_HEADING, cls, 0, "stopUpdatingHeading",
                       (void *)cl_hook_noop_void);
        cl_swizzle_one(CL_HOOK_START_REGION, cls, 0, "startMonitoringForRegion:",
                       (void *)cl_hook_noop_region);
        cl_swizzle_one(CL_HOOK_STOP_REGION, cls, 0, "stopMonitoringForRegion:",
                       (void *)cl_hook_noop_region);
        cl_swizzle_one(CL_HOOK_GET_LOCATION, cls, 0, "location",
                       (void *)cl_hook_location);
        cl_swizzle_one(CL_HOOK_GET_REGIONS, cls, 0, "monitoredRegions",
                       (void *)cl_hook_monitoredRegions);
        if (!(g_cl_extra_hooks & 1u)) {
            void *sel = cl_p_sel_registerName("setDelegate:");
            void *m = sel ? cl_p_class_getInstanceMethod(cls, sel) : NULL;
            if (m) {
                void *orig = cl_p_method_setImplementation(m, cl_sign_fn((void *)cl_hook_setDelegate));
                if (orig) {
                    cl_orig_setDelegate = (void (*)(void *, void *, void *))orig;
                    g_cl_extra_hooks |= 1u;
                }
            }
        }
        if (!(g_cl_extra_hooks & 2u)) {
            void *sel = cl_p_sel_registerName("isAuthorizedForWidgetUpdates");
            void *m = sel ? cl_p_class_getInstanceMethod(cls, sel) : NULL;
            if (m && cl_p_method_setImplementation(m, cl_sign_fn((void *)cl_hook_isAuthorizedForWidgetUpdates))) {
                g_cl_extra_hooks |= 2u;
            }
        }
    }
    after = g_cl_hooks;

    if (after != CL_HOOK_ALL && !g_cl_load_watcher_registered && cl_p_objc_addLoadImageFunc) {
        g_cl_load_watcher_registered = 1;
        register_watcher = 1;
        add_load_fn = cl_p_objc_addLoadImageFunc;
    }
    __atomic_store_n(&g_cl_installing, 0, __ATOMIC_RELEASE);

    if (after != before && before == 0) {
        cl_log("[corelocation] CLLocationManager hooks installed (background GPS safe, no fake fix)\n");
    }

    if (register_watcher && add_load_fn) {
        __atomic_store_n(&g_cl_in_register, 1, __ATOMIC_RELEASE);
        add_load_fn((void (*)(const void *))cl_sign_fn((void *)cl_on_objc_load_image));
        __atomic_store_n(&g_cl_in_register, 0, __ATOMIC_RELEASE);
    }

    return after != 0 ? 0 : -1;
}

unsigned corelocation_installed_mask(void) {
    return __atomic_load_n(&g_cl_hooks_pub, __ATOMIC_ACQUIRE);
}

#ifdef CL_HOST_TEST
void corelocation_test_configure(const cl_ops_t *ops) {
    cl_lock();
    g_cl_ops = ops;
    cl_p_objc_getClass = NULL;
    cl_p_sel_registerName = NULL;
    cl_p_class_getClassMethod = NULL;
    cl_p_class_getInstanceMethod = NULL;
    cl_p_method_setImplementation = NULL;
    cl_p_objc_msgSend = NULL;
    cl_p_dispatch_async_f = NULL;
    cl_dispatch_main_q = NULL;
    cl_p_pool_push = NULL;
    cl_p_pool_pop = NULL;
    cl_p_objc_addLoadImageFunc = NULL;
    cl_orig_setDelegate = NULL;
    g_cl_syms_resolved = 0;
    g_cl_hooks = 0;
    __atomic_store_n(&g_cl_hooks_pub, 0, __ATOMIC_RELEASE);
    g_cl_extra_hooks = 0;
    g_cl_load_watcher_registered = 0;
    __atomic_store_n(&g_cl_in_register, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_cl_reinstall_queued, 0, __ATOMIC_RELEASE);
    g_cl_loaded = 0;
    g_cl_status = CL_AUTH_NOT_DETERMINED;
    for (unsigned i = 0; i < CL_MAX_INSTANCES; i++) {
        g_cl_instances[i].obj = NULL;
        g_cl_instances[i].allows_bg = 0;
        g_cl_instances[i].pauses_auto = 1;
        g_cl_instances[i].shows_bg_ind = 0;
        g_cl_instances[i].updating = 0;
        g_cl_instances[i].seq = 0;
    }
    g_cl_instance_seq = 0;
    cl_unlock();
}

void corelocation_test_reset(void) {
    corelocation_test_configure(g_cl_ops);
}

void corelocation_test_reset_memory_state(void) {
    cl_lock();
    g_cl_loaded = 0;
    g_cl_status = CL_AUTH_NOT_DETERMINED;
    cl_unlock();
}

int32_t corelocation_test_get_status(void) {
    cl_lock();
    int32_t st = g_cl_status;
    cl_unlock();
    return st;
}

void *corelocation_test_hook_imp(unsigned hook_bit) {
    if (!(corelocation_installed_mask() & hook_bit)) return NULL;
    switch (hook_bit) {
    case CL_HOOK_CLS_SERVICES_ENABLED:
    case CL_HOOK_INST_SERVICES_EN:     return (void *)cl_hook_locationServicesEnabled;
    case CL_HOOK_CLS_AUTH_STATUS:
    case CL_HOOK_INST_AUTH_STATUS:     return (void *)cl_hook_authorizationStatus;
    case CL_HOOK_ACCURACY_AUTH:        return (void *)cl_hook_accuracyAuthorization;
    case CL_HOOK_SET_ALLOWS_BG:        return (void *)cl_hook_setAllowsBackgroundLocationUpdates;
    case CL_HOOK_GET_ALLOWS_BG:        return (void *)cl_hook_allowsBackgroundLocationUpdates;
    case CL_HOOK_SET_PAUSES:           return (void *)cl_hook_setPausesLocationUpdatesAutomatically;
    case CL_HOOK_GET_PAUSES:           return (void *)cl_hook_pausesLocationUpdatesAutomatically;
    case CL_HOOK_SET_SHOWS_BG_IND:     return (void *)cl_hook_setShowsBackgroundLocationIndicator;
    case CL_HOOK_GET_SHOWS_BG_IND:     return (void *)cl_hook_showsBackgroundLocationIndicator;
    case CL_HOOK_REQ_WHEN_IN_USE:      return (void *)cl_hook_requestWhenInUseAuthorization;
    case CL_HOOK_REQ_ALWAYS:           return (void *)cl_hook_requestAlwaysAuthorization;
    case CL_HOOK_START_LOC:            return (void *)cl_hook_startUpdatingLocation;
    case CL_HOOK_STOP_LOC:             return (void *)cl_hook_stopUpdatingLocation;
    case CL_HOOK_REQ_LOCATION:         return (void *)cl_hook_requestLocation;
    case CL_HOOK_GET_LOCATION:         return (void *)cl_hook_location;
    case CL_HOOK_GET_REGIONS:          return (void *)cl_hook_monitoredRegions;
    default:                           return NULL;
    }
}

void corelocation_test_simulate_image_load(const void *mh) {
    cl_on_objc_load_image(mh);
}
#endif /* CL_HOST_TEST */
