/*
 * att_tracking.c - AppTrackingTransparency & AdSupport runtime bridge.
 *
 * 23G90 findings:
 *   - +[ATTrackingManager trackingAuthorizationStatus] and
 *     +[ATTrackingManager requestTrackingAuthorizationWithCompletionHandler:]
 *     query MCProfileConnection (missing profiled XPC -> Restricted),
 *     UMUserManager, and TCC.framework tcc_server_message_request_authorization
 *     over com.apple.tccd (missing -> error / stuck NotDetermined / no prompt).
 *   - +[ATTrackingEnforcementManager shouldEnforceTrackingWithReasonCode:]
 *     opens an NSXPCConnection to
 *     com.apple.AppTrackingTransparency.EnforcementService (missing).
 *   - -[ASIdentifierManager advertisingIdentifier] queries MCProfileConnection,
 *     UMUserManager, and LSApplicationWorkspace deviceIdentifierForAdvertising
 *     (unimplemented lsd XPC).
 *   - -[ASIdentifierManager isAdvertisingTrackingEnabled] calls
 *     ATTrackingEnforcementManager and MCProfileConnection.
 *
 * Hooking those ObjC methods dynamically via method_setImplementation avoids
 * every missing daemon/XPC dependency, presents a native iOS-style
 * UIAlertController when status is NotDetermined, persists the user's choice
 * and per-app IDFA UUID in <home>/Library/Preferences/ioswine-att-status.txt
 * (mode 0600), and falls back cleanly without hanging if called headlessly
 * or before a presenter view controller is attached.
 *
 * Freestanding C11, no libc, no malloc, no __thread. No function-pointer
 * tables in static data. No em dashes are used in this file.
 */
#include "att_tracking.h"
#include "lsk_klock.h"

#ifdef ATT_HOST_TEST
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <sys/file.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "tcc_hooks.h"
#else
#include "container.h"
#include "linux.h"
#include "tcc_hooks.h"
#if __has_feature(ptrauth_calls)
#include <ptrauth.h>
#endif
extern const char *lsk_getenv(const char *name);

/* Linux asm-generic/arm64 struct stat (128 bytes). */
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
} att_stat_t;
_Static_assert(sizeof(att_stat_t) == 128, "arm64 Linux struct stat size");

#define ATT_SYS_FLOCK    32
#define ATT_O_CREAT      0100
#define ATT_O_EXCL       0200
#define ATT_O_NONBLOCK   04000
#define ATT_O_DIRECTORY  040000
#define ATT_O_NOFOLLOW   0100000
#define ATT_O_CLOEXEC    02000000
#define ATT_LOCK_EX      2
#endif

/* dyld4::gAPIs in libdyld (__TPRO_CONST), pinned 23G90 cache.
 * Same addresses cadisplay.c, mainscreen.c, and snapshot.c use. */
#define ATT_GAPIS_ADDR     0x1ec954040ULL
#define ATT_GAPIS_OBJ_DISC 0x63faULL
#define ATT_SLOT_DLSYM     16ULL
#define ATT_DIV_DLSYM      0x839dULL

#define ATT_MAX_PENDING        32u
#define ATT_STATUS_FILE_MAX    256u
#define ATT_DEFAULT_WAIT_MS    3000u
#define ATT_MAX_WAIT_MS        10000u
#define ATT_RETRY_INTERVAL_MS  150u
#define ATT_ZERO_UUID          "00000000-0000-0000-0000-000000000000"
#define ATT_STATUS_FILENAME    "ioswine-att-status.txt"
#define ATT_STATUS_TMPNAME     "ioswine-att-status.tmp"

/* ------------------------------------------------------------------ */
/* Objective-C Block ABI structs (arm64e PAC-aware, pure C11)          */
/* ------------------------------------------------------------------ */

struct att_completion_block {
#if __has_feature(ptrauth_calls)
    void *__ptrauth_objc_isa_pointer isa;
#else
    void *isa;
#endif
    int32_t flags;
    int32_t reserved;
#if __has_feature(ptrauth_calls)
    void (*__ptrauth(ptrauth_key_asia, 1, 0) invoke)(void *block, uint64_t status);
#else
    void (*invoke)(void *block, uint64_t status);
#endif
    const void *descriptor;
};

struct att_action_block_desc {
    uintptr_t reserved;
    uintptr_t size;
    const char *signature;
    const char *layout;
};

struct att_action_block {
#if __has_feature(ptrauth_calls)
    void *__ptrauth_objc_isa_pointer isa;
#else
    void *isa;
#endif
    int32_t flags;
    int32_t reserved;
#if __has_feature(ptrauth_calls)
    void (*__ptrauth(ptrauth_key_asia, 1, 0) invoke)(void *block, void *action);
#else
    void (*invoke)(void *block, void *action);
#endif
    const struct att_action_block_desc *descriptor;
    uint64_t decision_status;
    uint64_t request_gen;
};

_Static_assert(offsetof(struct att_completion_block, invoke) == 16, "completion block invoke offset");
_Static_assert(offsetof(struct att_action_block, invoke) == 16, "action block invoke offset");
_Static_assert(offsetof(struct att_action_block, descriptor) == 24, "action block descriptor offset");

/* ------------------------------------------------------------------ */
/* Resolved runtime symbols (individual statics, no function tables)   */
/* ------------------------------------------------------------------ */

static void *(*att_p_objc_getClass)(const char *name);
static void *(*att_p_sel_registerName)(const char *name);
static void *(*att_p_class_getClassMethod)(void *cls, void *sel);
static void *(*att_p_class_getInstanceMethod)(void *cls, void *sel);
static void *(*att_p_method_setImplementation)(void *method, void *imp);
static void *att_p_objc_msgSend;

static void (*att_p_dispatch_async_f)(void *queue, void *ctx, void (*work)(void *));
static void (*att_p_dispatch_after_f)(uint64_t when, void *queue, void *ctx, void (*work)(void *));
static uint64_t (*att_p_dispatch_time)(uint64_t when, int64_t delta);
static void *att_dispatch_main_q;

static void *(*att_p_Block_copy)(const void *block);
static void (*att_p_Block_release)(const void *block);
static void *att_ns_stack_block_isa;

static void *(*att_p_pool_push)(void);
static void (*att_p_pool_pop)(void *pool);
static void (*att_p_objc_addLoadImageFunc)(void (*func)(const void *mh));

static int g_att_syms_resolved;
static unsigned g_att_hooks;
static unsigned g_att_hooks_pub;
static int g_att_load_watcher_registered;
static int g_att_in_register;
static int g_att_reinstall_queued;
static volatile int g_att_installing;

/* Persisted & in-flight state (protected by g_att_lock). */
static volatile int g_att_lock;
static int g_att_loaded;
static uint64_t g_att_status = ATT_STATUS_NOT_DETERMINED;
static char g_att_uuid[37];
static int g_att_has_uuid;

static int g_att_prompt_active;
static uint64_t g_att_prompt_gen;
static uint32_t g_att_retry_count;
static void *g_att_pending[ATT_MAX_PENDING];
static unsigned g_att_pending_count;

static uint64_t g_att_fallback_rng_ctr;

#ifdef ATT_HOST_TEST
static const att_ops_t *g_att_ops;
#endif

/* ------------------------------------------------------------------ */
/* Freestanding string & byte helpers                                  */
/* ------------------------------------------------------------------ */

static size_t att_strlen(const char *s) {
    size_t n = 0;
    if (!s) return 0;
    while (s[n]) n++;
    return n;
}

static void att_memcpy(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0; i < n; i++) d[i] = s[i];
}

static char att_lower(char c) {
    return (c >= 'A' && c <= 'Z') ? (char)(c + ('a' - 'A')) : c;
}

static char att_upper(char c) {
    return (c >= 'a' && c <= 'z') ? (char)(c - ('a' - 'A')) : c;
}

static int att_streq(const char *a, const char *b) {
    if (!a || !b) return 0;
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

static int att_streq_ci(const char *a, const char *b) {
    if (!a || !b) return 0;
    while (*a && att_lower(*a) == att_lower(*b)) {
        a++;
        b++;
    }
    return att_lower(*a) == att_lower(*b);
}

static int att_streq1(const char *s, char c) {
    return s != NULL && s[0] == c && s[1] == '\0';
}

static int att_is_space(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

static int att_is_hex(char c) {
    return (c >= '0' && c <= '9') ||
           (c >= 'a' && c <= 'f') ||
           (c >= 'A' && c <= 'F');
}

static int att_ends_with(const char *s, size_t slen, const char *suffix) {
    size_t suflen = att_strlen(suffix);
    if (slen < suflen) return 0;
    for (size_t i = 0; i < suflen; i++) {
        if (s[slen - suflen + i] != suffix[i]) return 0;
    }
    return 1;
}

static size_t att_append(char *dst, size_t pos, size_t cap, const char *src) {
    if (!dst || cap == 0 || pos >= cap - 1) return pos;
    if (!src) return pos;
    while (*src && pos < cap - 1) {
        dst[pos++] = *src++;
    }
    dst[pos] = '\0';
    return pos;
}

/* ------------------------------------------------------------------ */
/* Spinlock                                                            */
/* ------------------------------------------------------------------ */

static void att_yield(void) {
#ifdef ATT_HOST_TEST
    sched_yield();
#elif defined(__aarch64__)
    (void)sys0(SYS_sched_yield);
#endif
}

static void att_lock(void) {
    lsk_kenter();
    while (__atomic_exchange_n(&g_att_lock, 1, __ATOMIC_ACQUIRE)) {
        att_yield();
    }
}

static void att_unlock(void) {
    __atomic_store_n(&g_att_lock, 0, __ATOMIC_RELEASE);
    lsk_kexit();
}

/* ------------------------------------------------------------------ */
/* Platform glue (logging, env, thread check, random, dlsym, PAC)      */
/* ------------------------------------------------------------------ */

static void att_log(const char *s) {
    size_t n = att_strlen(s);
    if (n == 0) return;
#ifdef ATT_HOST_TEST
    if (g_att_ops && g_att_ops->log_fn) g_att_ops->log_fn(s, n);
#elif defined(__aarch64__)
    (void)sys_write(2, s, n);
#endif
}

static const char *att_getenv(const char *name) {
    if (!name) return NULL;
#ifdef ATT_HOST_TEST
    if (g_att_ops && g_att_ops->getenv_fn) return g_att_ops->getenv_fn(name);
    return NULL;
#elif defined(__aarch64__)
    return lsk_getenv(name);
#else
    return NULL;
#endif
}

static __attribute__((unused)) int att_is_main_thread(void) {
#ifdef ATT_HOST_TEST
    if (g_att_ops && g_att_ops->is_main_thread_fn) return g_att_ops->is_main_thread_fn();
    return 1;
#elif defined(__aarch64__)
    return sys0(SYS_gettid) == sys0(SYS_getpid);
#else
    return 1;
#endif
}

static void *att_sign_fn(void *p) {
    if (!p) return NULL;
#if defined(__aarch64__) && !defined(ATT_HOST_TEST)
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

#if defined(__aarch64__) && !defined(ATT_HOST_TEST)
static __attribute__((noinline)) void *att_gapis_call2(uint64_t slot, uint64_t div,
                                                       uint64_t arg1, uint64_t arg2) {
    uint64_t obj = *(volatile uint64_t *)ATT_GAPIS_ADDR;
    uint64_t vt;
    uint64_t obj_div;
    uint64_t slot_addr;
    uint64_t fn;
    uint64_t fn_div;
    if (!obj) return NULL;
    vt = *(volatile uint64_t *)obj;
    obj_div = (obj & 0x0000ffffffffffffULL) | (ATT_GAPIS_OBJ_DISC << 48);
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

static void *att_dlsym(const char *name) {
    if (!name) return NULL;
#ifdef ATT_HOST_TEST
    if (g_att_ops && g_att_ops->dlsym_fn) return g_att_ops->dlsym_fn(name);
    return NULL;
#elif defined(__aarch64__)
    return att_gapis_call2(ATT_SLOT_DLSYM, ATT_DIV_DLSYM,
                           (uint64_t)(intptr_t)-2 /* RTLD_DEFAULT */, (uint64_t)name);
#else
    return NULL;
#endif
}

static const char *att_home_dir(void) {
#ifdef ATT_HOST_TEST
    if (g_att_ops && g_att_ops->home_dir_fn) return g_att_ops->home_dir_fn();
    return NULL;
#else
    const char *home = container_home();
    if (!home) {
        (void)container_setup();
        home = container_home();
    }
    if (!home || home[0] != '/' || !home[1]) return NULL;
    /* Do not persist into the fallback /var/mobile or /var/root when neither
     * CFFIXED_USER_HOME nor HOME was explicitly set by the launcher. */
    if ((att_streq(home, CONTAINER_HOME_MOBILE) || att_streq(home, CONTAINER_HOME_ROOT)) &&
        !att_getenv(CONTAINER_ENV_FIXED_HOME) && !att_getenv(CONTAINER_ENV_HOME)) {
        return NULL;
    }
    return home;
#endif
}

static void att_random_bytes(uint8_t *buf, size_t len) {
#ifdef ATT_HOST_TEST
    if (g_att_ops && g_att_ops->random_bytes_fn &&
        g_att_ops->random_bytes_fn(buf, len) == 0) {
        return;
    }
    {
        size_t off = 0;
        while (off < len) {
            ssize_t r = getrandom(buf + off, len - off, 0);
            if (r < 0 && errno == EINTR) continue;
            if (r <= 0) break;
            off += (size_t)r;
        }
        if (off == len) return;
    }
#elif defined(__aarch64__)
    {
        size_t off = 0;
        while (off < len) {
            long r = sys3(SYS_getrandom, buf + off, len - off, 0);
            if (r == -4 /* EINTR */) continue;
            if (r <= 0) break;
            off += (size_t)r;
        }
        if (off == len) return;
    }
#endif
    /* Fallback PRNG only if getrandom failed (never leaves all-zeros). */
    {
        uint64_t s = __atomic_add_fetch(&g_att_fallback_rng_ctr, 1, __ATOMIC_RELAXED);
#ifdef ATT_HOST_TEST
        struct timespec ts;
        if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
            s ^= ((uint64_t)ts.tv_sec << 32) ^ (uint64_t)ts.tv_nsec;
        }
        s ^= (uint64_t)(uintptr_t)buf ^ ((uint64_t)getpid() << 16);
#elif defined(__aarch64__)
        struct { long s; long ns; } ts = {0, 0};
        (void)sys2(SYS_clock_gettime, 1 /* CLOCK_MONOTONIC */, &ts);
        s ^= ((uint64_t)ts.s << 32) ^ (uint64_t)ts.ns;
        s ^= (uint64_t)(uintptr_t)buf ^ ((uint64_t)sys0(SYS_getpid) << 16);
#endif
        for (size_t i = 0; i < len; i++) {
            s += 0x9e3779b97f4a7c15ULL;
            uint64_t z = s;
            z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
            z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
            z = z ^ (z >> 31);
            buf[i] = (uint8_t)(z & 0xffu);
        }
    }
}

/* ------------------------------------------------------------------ */
/* UUID validation / generation & status file codec                    */
/* ------------------------------------------------------------------ */

int att_tracking_validate_uuid(const char *s, char norm_out[37]) {
    char tmp[37];
    int all_zero = 1;
    if (!s) return 0;
    for (unsigned i = 0; i < 36u; i++) {
        char c = s[i];
        if (!c) return 0;
        if (i == 8u || i == 13u || i == 18u || i == 23u) {
            if (c != '-') return 0;
            tmp[i] = '-';
        } else {
            if (!att_is_hex(c)) return 0;
            c = att_upper(c);
            if (c != '0') all_zero = 0;
            tmp[i] = c;
        }
    }
    if (s[36] != '\0') return 0;
    if (all_zero) return 0;
    tmp[36] = '\0';
    if (norm_out) att_memcpy(norm_out, tmp, 37);
    return 1;
}

static void att_generate_uuid_v4(char out[37]) {
    static const char hex[] = "0123456789ABCDEF";
    uint8_t b[16];
    att_random_bytes(b, sizeof(b));
    /* RFC 4122 version 4, variant 1 (10xxxxxx). */
    b[6] = (uint8_t)((b[6] & 0x0fu) | 0x40u);
    b[8] = (uint8_t)((b[8] & 0x3fu) | 0x80u);
    unsigned pos = 0;
    for (unsigned i = 0; i < 16u; i++) {
        if (i == 4u || i == 6u || i == 8u || i == 10u) out[pos++] = '-';
        out[pos++] = hex[(b[i] >> 4) & 0x0fu];
        out[pos++] = hex[b[i] & 0x0fu];
    }
    out[36] = '\0';
}

static int att_parse_status_token(const char *tok, uint64_t *out) {
    if (!tok || !tok[0] || !out) return 0;
    if (att_streq(tok, "0") || att_streq_ci(tok, "not_determined") ||
        att_streq_ci(tok, "notdetermined")) {
        *out = ATT_STATUS_NOT_DETERMINED;
        return 1;
    }
    if (att_streq(tok, "1") || att_streq_ci(tok, "restricted")) {
        *out = ATT_STATUS_RESTRICTED;
        return 1;
    }
    if (att_streq(tok, "2") || att_streq_ci(tok, "denied") ||
        att_streq_ci(tok, "deny")) {
        *out = ATT_STATUS_DENIED;
        return 1;
    }
    if (att_streq(tok, "3") || att_streq_ci(tok, "authorized") ||
        att_streq_ci(tok, "allow")) {
        *out = ATT_STATUS_AUTHORIZED;
        return 1;
    }
    return 0;
}

int att_tracking_parse_status_file(const char *buf, size_t len,
                                   uint64_t *status_out,
                                   char uuid_out[37], int *has_uuid_out) {
    int got_status = 0;
    int got_uuid = 0;
    uint64_t st = ATT_STATUS_NOT_DETERMINED;
    char uuid[37];
    size_t i = 0;

    if (!buf || len == 0 || len > ATT_STATUS_FILE_MAX || !status_out) return 0;
    uuid[0] = '\0';

    while (i < len) {
        size_t start = i;
        while (i < len && buf[i] != '\n' && buf[i] != '\r') {
            if (buf[i] == '\0') return 0;
            i++;
        }
        size_t end = i;
        while (i < len && (buf[i] == '\n' || buf[i] == '\r')) i++;

        while (start < end && att_is_space(buf[start])) start++;
        while (end > start && att_is_space(buf[end - 1])) end--;
        if (start == end || buf[start] == '#') continue;

        char line[128];
        size_t llen = end - start;
        if (llen >= sizeof(line)) continue;
        att_memcpy(line, buf + start, llen);
        line[llen] = '\0';

        size_t eq = 0;
        while (eq < llen && line[eq] != '=') eq++;
        if (eq < llen) {
            line[eq] = '\0';
            const char *k = line;
            const char *v = line + eq + 1;
            while (*v && att_is_space(*v)) v++;
            if (att_streq_ci(k, "status")) {
                if (att_parse_status_token(v, &st)) got_status = 1;
            } else if (att_streq_ci(k, "uuid")) {
                if (att_tracking_validate_uuid(v, uuid)) got_uuid = 1;
            }
        } else {
            if (att_parse_status_token(line, &st)) got_status = 1;
        }
    }

    if (!got_status) return 0;
    *status_out = st;
    if (uuid_out) {
        if (got_uuid) att_memcpy(uuid_out, uuid, 37);
        else uuid_out[0] = '\0';
    }
    if (has_uuid_out) *has_uuid_out = got_uuid;
    return 1;
}

int att_tracking_format_status_file(uint64_t status, const char *uuid,
                                    char *out, size_t cap, size_t *len_out) {
    char norm[37];
    int has_uuid = 0;
    size_t pos = 0;

    if (!out || cap < 16 || status > ATT_STATUS_AUTHORIZED) return 0;
    if (uuid && uuid[0]) {
        if (!att_tracking_validate_uuid(uuid, norm)) return 0;
        has_uuid = 1;
    }

    out[0] = '\0';
    pos = att_append(out, pos, cap, "status=");
    if (pos + 2 >= cap) return 0;
    out[pos++] = (char)('0' + (int)status);
    out[pos++] = '\n';
    out[pos] = '\0';

    if (has_uuid) {
        if (pos + 5 + 36 + 1 >= cap) return 0;
        pos = att_append(out, pos, cap, "uuid=");
        pos = att_append(out, pos, cap, norm);
        out[pos++] = '\n';
        out[pos] = '\0';
    }

    if (len_out) *len_out = pos;
    return 1;
}

/* ------------------------------------------------------------------ */
/* Private file persistence under <home>/Library/Preferences/          */
/* ------------------------------------------------------------------ */

static int att_fs_open_dir(int parent, const char *name, int create) {
#ifdef ATT_HOST_TEST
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
                     O_RDONLY | ATT_O_DIRECTORY | ATT_O_NOFOLLOW | ATT_O_CLOEXEC, 0);
#endif
}

static void att_fs_close(int fd) {
    if (fd < 0) return;
#ifdef ATT_HOST_TEST
    (void)close(fd);
#else
    (void)sys1(SYS_close, fd);
#endif
}

static int att_open_prefs_dir(int create) {
    const char *home = att_home_dir();
    if (!home || home[0] != '/' || !home[1]) return -1;
    int root = att_fs_open_dir(AT_FDCWD, home, 0);
    if (root < 0) return -1;
    int lib = att_fs_open_dir(root, "Library", create);
    att_fs_close(root);
    if (lib < 0) return -1;
    int prefs = att_fs_open_dir(lib, "Preferences", create);
    att_fs_close(lib);
    return prefs;
}

static int att_store_load(uint64_t *status_out, char uuid_out[37], int *has_uuid_out) {
    int dir = att_open_prefs_dir(0);
    if (dir < 0) return 0;

    int fd;
#ifdef ATT_HOST_TEST
    fd = openat(dir, ATT_STATUS_FILENAME, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
#else
    fd = (int)sys4(SYS_openat, dir, ATT_STATUS_FILENAME,
                   O_RDONLY | ATT_O_NOFOLLOW | ATT_O_CLOEXEC | ATT_O_NONBLOCK, 0);
#endif
    att_fs_close(dir);
    if (fd < 0) return 0;

    char buf[ATT_STATUS_FILE_MAX];
    size_t total = 0;
    int ok = 0;

#ifdef ATT_HOST_TEST
    struct stat st;
    if (fstat(fd, &st) == 0 &&
        S_ISREG(st.st_mode) &&
        st.st_nlink == 1 &&
        (st.st_mode & 0002) == 0 &&
        st.st_size > 0 && (uint64_t)st.st_size <= sizeof(buf)) {
        size_t need = (size_t)st.st_size;
        while (total < need) {
            ssize_t n = read(fd, buf + total, need - total);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) break;
            total += (size_t)n;
        }
        if (total == need) {
            ok = att_tracking_parse_status_file(buf, total, status_out, uuid_out, has_uuid_out);
        }
    }
#else
    att_stat_t st;
    if (sys2(SYS_fstat, fd, &st) == 0 &&
        (st.st_mode & 0170000u) == 0100000u &&
        st.st_nlink == 1 &&
        (st.st_mode & 0002u) == 0 &&
        st.st_size > 0 && (uint64_t)st.st_size <= sizeof(buf)) {
        size_t need = (size_t)st.st_size;
        while (total < need) {
            long n = sys3(SYS_read, fd, buf + total, need - total);
            if (n == -4 /* EINTR */) continue;
            if (n <= 0) break;
            total += (size_t)n;
        }
        if (total == need) {
            ok = att_tracking_parse_status_file(buf, total, status_out, uuid_out, has_uuid_out);
        }
    }
#endif
    att_fs_close(fd);
    return ok;
}

static int att_store_save(uint64_t status, const char *uuid) {
    char buf[ATT_STATUS_FILE_MAX];
    size_t len = 0;
    if (!att_tracking_format_status_file(status, uuid, buf, sizeof(buf), &len)) return 0;

    int dir = att_open_prefs_dir(1);
    if (dir < 0) return 0;

    int ok = 0;
#ifdef ATT_HOST_TEST
    while (flock(dir, LOCK_EX) < 0) {
        if (errno != EINTR) goto done;
    }
    if (unlinkat(dir, ATT_STATUS_TMPNAME, 0) < 0 && errno != ENOENT) goto done;
    {
        int fd = openat(dir, ATT_STATUS_TMPNAME,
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
        if (wr_ok && renameat(dir, ATT_STATUS_TMPNAME, dir, ATT_STATUS_FILENAME) == 0) {
            (void)fsync(dir);
            ok = 1;
        } else {
            (void)unlinkat(dir, ATT_STATUS_TMPNAME, 0);
        }
    }
#else
    {
        long lk;
        do { lk = sys2(ATT_SYS_FLOCK, dir, ATT_LOCK_EX); } while (lk == -4 /* EINTR */);
        if (lk < 0) goto done;
        long ul = sys3(SYS_unlinkat, dir, ATT_STATUS_TMPNAME, 0);
        if (ul < 0 && ul != -2 /* ENOENT */) goto done;
        int fd = (int)sys4(SYS_openat, dir, ATT_STATUS_TMPNAME,
                           O_WRONLY | ATT_O_CREAT | ATT_O_EXCL | ATT_O_NOFOLLOW | ATT_O_CLOEXEC,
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
        if (rc == 0 && sys4(SYS_renameat, dir, ATT_STATUS_TMPNAME, dir, ATT_STATUS_FILENAME) == 0) {
            (void)sys1(SYS_fsync, dir);
            ok = 1;
        } else {
            (void)sys3(SYS_unlinkat, dir, ATT_STATUS_TMPNAME, 0);
        }
    }
#endif
done:
    att_fs_close(dir);
    return ok;
}

/* ------------------------------------------------------------------ */
/* Env policy helpers                                                  */
/* ------------------------------------------------------------------ */

/* Parse IOSWINE_ATT_DEFAULT: returns 1 when explicitly set to
 * authorized/denied/restricted, 0 for unset / prompt / invalid. */
static int att_parse_default_env(uint64_t *status_out) {
    const char *v = att_getenv("IOSWINE_ATT_DEFAULT");
    if (!v || !v[0]) return 0;
    if (att_streq_ci(v, "prompt") || att_streq_ci(v, "ask") || att_streq(v, "0")) return 0;
    uint64_t st = ATT_STATUS_NOT_DETERMINED;
    if (!att_parse_status_token(v, &st)) return 0;
    if (st == ATT_STATUS_NOT_DETERMINED) return 0;
    if (status_out) *status_out = st;
    return 1;
}

/* Parse IOSWINE_ATT_WAIT_MS (decimal ms, clamped to 0..10000). */
static uint32_t att_wait_budget_ms(void) {
    const char *s = att_getenv("IOSWINE_ATT_WAIT_MS");
    uint32_t v = 0;
    uint32_t digits = 0;
    if (!s) return ATT_DEFAULT_WAIT_MS;
    while (*s >= '0' && *s <= '9' && digits < 6) {
        v = v * 10u + (uint32_t)(*s - '0');
        s++;
        digits++;
    }
    if (digits == 0 || *s != '\0') return ATT_DEFAULT_WAIT_MS;
    if (v > ATT_MAX_WAIT_MS) v = ATT_MAX_WAIT_MS;
    return v;
}

/* ------------------------------------------------------------------ */
/* Objective-C message helpers                                         */
/* ------------------------------------------------------------------ */

static void *att_sel(const char *name) {
    return (att_p_sel_registerName && name) ? att_p_sel_registerName(name) : NULL;
}

static void *att_cls(const char *name) {
    return (att_p_objc_getClass && name) ? att_p_objc_getClass(name) : NULL;
}

static int att_responds(void *obj, void *sel) {
    void *rsel;
    if (!obj || !sel || !att_p_objc_msgSend) return 0;
    rsel = att_sel("respondsToSelector:");
    if (!rsel) return 0;
    return ((uint8_t (*)(void *, void *, void *))att_p_objc_msgSend)(obj, rsel, sel) ? 1 : 0;
}

static void *att_msg_id(void *obj, void *sel) {
    if (!obj || !sel || !att_p_objc_msgSend) return NULL;
    return ((void *(*)(void *, void *))att_p_objc_msgSend)(obj, sel);
}

static void *att_msg_id_1(void *obj, void *sel, void *a1) {
    if (!obj || !sel || !att_p_objc_msgSend) return NULL;
    return ((void *(*)(void *, void *, void *))att_p_objc_msgSend)(obj, sel, a1);
}

static uint64_t att_msg_u64(void *obj, void *sel) {
    if (!obj || !sel || !att_p_objc_msgSend) return 0;
    return ((uint64_t (*)(void *, void *))att_p_objc_msgSend)(obj, sel);
}

static int64_t att_msg_i64(void *obj, void *sel) {
    if (!obj || !sel || !att_p_objc_msgSend) return 0;
    return ((int64_t (*)(void *, void *))att_p_objc_msgSend)(obj, sel);
}

static uint8_t att_msg_bool(void *obj, void *sel) {
    if (!obj || !sel || !att_p_objc_msgSend) return 0;
    return ((uint8_t (*)(void *, void *))att_p_objc_msgSend)(obj, sel) ? 1 : 0;
}

static void *att_msg_id_u64(void *obj, void *sel, uint64_t a1) {
    if (!obj || !sel || !att_p_objc_msgSend) return NULL;
    return ((void *(*)(void *, void *, uint64_t))att_p_objc_msgSend)(obj, sel, a1);
}

static void att_msg_void(void *obj, void *sel) {
    if (!obj || !sel || !att_p_objc_msgSend) return;
    ((void (*)(void *, void *))att_p_objc_msgSend)(obj, sel);
}

static void att_msg_void_id(void *obj, void *sel, void *a1) {
    if (!obj || !sel || !att_p_objc_msgSend) return;
    ((void (*)(void *, void *, void *))att_p_objc_msgSend)(obj, sel, a1);
}

static void *att_nsstring(const char *utf8) {
    void *cls = att_cls("NSString");
    void *sel = att_sel("stringWithUTF8String:");
    if (!cls || !sel || !utf8 || !att_p_objc_msgSend) return NULL;
    return ((void *(*)(void *, void *, const char *))att_p_objc_msgSend)(cls, sel, utf8);
}

static void *att_pool_push(void) {
    return att_p_pool_push ? att_p_pool_push() : NULL;
}

static void att_pool_pop(void *pool) {
    if (att_p_pool_pop && pool) att_p_pool_pop(pool);
}

static void *att_block_copy(void *block) {
    if (!block) return NULL;
    if (att_p_Block_copy) return att_p_Block_copy(block);
    {
        void *sel = att_sel("copy");
        if (sel && att_responds(block, sel)) return att_msg_id(block, sel);
    }
    return NULL;
}

static void att_block_release(void *block) {
    if (!block) return;
    if (att_p_Block_release) {
        att_p_Block_release(block);
        return;
    }
    {
        void *sel = att_sel("release");
        if (sel && att_responds(block, sel)) att_msg_void(block, sel);
    }
}

static void att_invoke_completion(void *block, uint64_t status) {
    struct att_completion_block *b;
    if (!block) return;
    b = (struct att_completion_block *)block;
    if (b->invoke) {
        b->invoke(b, status);
    }
}

/* Deferred delivery: the status is encoded in the trampoline so no context
 * allocation is needed. The block must already be _Block_copy'd; ownership
 * passes to the trampoline, which releases it after the call. */
static void att_deferred_run(void *block, uint64_t status) {
    void *pool = att_pool_push();
    att_invoke_completion(block, status);
    att_block_release(block);
    att_pool_pop(pool);
}
static void att_deferred_nd(void *b) { att_deferred_run(b, ATT_STATUS_NOT_DETERMINED); }
static void att_deferred_restricted(void *b) { att_deferred_run(b, ATT_STATUS_RESTRICTED); }
static void att_deferred_denied(void *b) { att_deferred_run(b, ATT_STATUS_DENIED); }
static void att_deferred_authorized(void *b) { att_deferred_run(b, ATT_STATUS_AUTHORIZED); }

/* Never call the completion in the caller's frame (W13 L2): the caller may
 * hold a lock. Consumes one reference of the already-copied block. */
static void att_defer_completion(void *copied, uint64_t status) {
    void (*fn)(void *);
    if (!copied) return;
    switch (status) {
    case ATT_STATUS_AUTHORIZED: fn = att_deferred_authorized; break;
    case ATT_STATUS_RESTRICTED: fn = att_deferred_restricted; break;
    case ATT_STATUS_NOT_DETERMINED: fn = att_deferred_nd; break;
    default: fn = att_deferred_denied; break;
    }
    if (att_p_dispatch_async_f && att_dispatch_main_q) {
        att_p_dispatch_async_f(att_dispatch_main_q, copied,
                               (void (*)(void *))att_sign_fn((void *)fn));
        return;
    }
    /* Unreachable once installed: install requires dispatch_async_f. */
    att_block_release(copied);
}

/* ------------------------------------------------------------------ */
/* Status & UUID state machine                                         */
/* ------------------------------------------------------------------ */

static void att_ensure_loaded(void) {
    int already;
    att_lock();
    already = g_att_loaded;
    att_unlock();
    if (already || !att_home_dir()) return; /* framework startup before the app home is ready */

    uint64_t disk_status = ATT_STATUS_NOT_DETERMINED;
    char disk_uuid[37];
    int disk_has_uuid = 0;
    disk_uuid[0] = '\0';
    int found = att_store_load(&disk_status, disk_uuid, &disk_has_uuid);

    att_lock();
    if (!g_att_loaded) {
        if (found) {
            g_att_status = disk_status;
            if (disk_has_uuid) {
                att_memcpy(g_att_uuid, disk_uuid, 37);
                g_att_has_uuid = 1;
            }
        }
        g_att_loaded = 1;
    }
    att_unlock();
}

static uint64_t att_get_effective_status(void) {
    uint64_t st;
    att_ensure_loaded();
    att_lock();
    st = g_att_status;
    att_unlock();
    if (st == ATT_STATUS_NOT_DETERMINED) {
        uint64_t env_st = ATT_STATUS_NOT_DETERMINED;
        if (att_parse_default_env(&env_st) && env_st == ATT_STATUS_RESTRICTED) {
            return ATT_STATUS_RESTRICTED;
        }
    }
    return st;
}

static void att_get_or_create_uuid(char out[37]) {
    int need_save = 0;
    uint64_t st = ATT_STATUS_NOT_DETERMINED;

    att_ensure_loaded();
    att_lock();
    st = g_att_status;
    if (!g_att_has_uuid) {
        att_generate_uuid_v4(g_att_uuid);
        g_att_has_uuid = 1;
        need_save = 1;
    }
    att_memcpy(out, g_att_uuid, 37);
    att_unlock();

    if (need_save) {
        (void)att_store_save(st, out);
    }
}

/* Complete the active prompt for generation `gen` with `status`.
 * Copies out pending callbacks and releases our lock BEFORE persisting
 * or invoking user blocks so callbacks can freely query ATT/AdSupport. */
static void att_finish_prompt(uint64_t gen, uint64_t status, int persist) {
    void *callbacks[ATT_MAX_PENDING];
    unsigned count = 0;
    char uuid_copy[37];
    int has_uuid = 0;

    uuid_copy[0] = '\0';
    att_lock();
    if (!g_att_prompt_active || g_att_prompt_gen != gen) {
        att_unlock();
        return;
    }
    if (persist) {
        g_att_status = status;
        g_att_loaded = 1;
        if (status == ATT_STATUS_AUTHORIZED && !g_att_has_uuid) {
            att_generate_uuid_v4(g_att_uuid);
            g_att_has_uuid = 1;
        }
    }
    if (g_att_has_uuid) {
        att_memcpy(uuid_copy, g_att_uuid, 37);
        has_uuid = 1;
    }
    count = g_att_pending_count;
    for (unsigned i = 0; i < count; i++) {
        callbacks[i] = g_att_pending[i];
        g_att_pending[i] = NULL;
    }
    g_att_pending_count = 0;
    g_att_prompt_active = 0;
    g_att_retry_count = 0;
    att_unlock();

    if (persist) {
        (void)att_store_save(status, has_uuid ? uuid_copy : NULL);
    }

    for (unsigned i = 0; i < count; i++) {
        att_invoke_completion(callbacks[i], status);
        att_block_release(callbacks[i]);
    }
}

/* ------------------------------------------------------------------ */
/* Native UIAlertController presentation                               */
/* ------------------------------------------------------------------ */

static size_t att_bundle_info_str(void *bundle, const char *key, char *buf, size_t cap) {
    void *sel_obj = att_sel("objectForInfoDictionaryKey:");
    void *sel_utf8 = att_sel("UTF8String");
    void *ns_key;
    void *val;
    const char *utf8;
    size_t start = 0;
    size_t len;

    if (!bundle || !key || !buf || cap < 2 || !sel_obj || !sel_utf8) return 0;
    if (!att_responds(bundle, sel_obj)) return 0;
    ns_key = att_nsstring(key);
    if (!ns_key) return 0;
    val = att_msg_id_1(bundle, sel_obj, ns_key);
    if (!val || !att_responds(val, sel_utf8)) return 0;
    utf8 = (const char *)att_msg_id(val, sel_utf8);
    if (!utf8) return 0;

    len = att_strlen(utf8);
    while (start < len && att_is_space(utf8[start])) start++;
    while (len > start && att_is_space(utf8[len - 1])) len--;
    if (len <= start) return 0;

    len -= start;
    if (len >= cap) len = cap - 1;
    att_memcpy(buf, utf8 + start, len);
    buf[len] = '\0';
    return len;
}

static void att_build_prompt_strings(char *title_buf, size_t title_cap,
                                     char *msg_buf, size_t msg_cap) {
    char app_name[128];
    void *bundle_cls = att_cls("NSBundle");
    void *sel_main = att_sel("mainBundle");
    void *bundle = NULL;
    size_t name_len = 0;
    size_t msg_len = 0;
    size_t pos = 0;

    if (bundle_cls && sel_main && att_responds(bundle_cls, sel_main)) {
        bundle = att_msg_id(bundle_cls, sel_main);
    }

    if (bundle) {
        name_len = att_bundle_info_str(bundle, "CFBundleDisplayName", app_name, sizeof(app_name));
        if (!name_len) name_len = att_bundle_info_str(bundle, "CFBundleName", app_name, sizeof(app_name));
        if (!name_len) name_len = att_bundle_info_str(bundle, "CFBundleExecutable", app_name, sizeof(app_name));
        msg_len = att_bundle_info_str(bundle, "NSUserTrackingUsageDescription", msg_buf, msg_cap);
    }
    if (!name_len) {
        att_memcpy(app_name, "This App", 9);
    }

    title_buf[0] = '\0';
    pos = att_append(title_buf, pos, title_cap, "Allow \xE2\x80\x9C");
    pos = att_append(title_buf, pos, title_cap, app_name);
    (void)att_append(title_buf, pos, title_cap,
                     "\xE2\x80\x9D to track your activity across other companies\xE2\x80\x99 apps and websites?");

    if (!msg_len) {
        msg_buf[0] = '\0';
        (void)att_append(msg_buf, 0, msg_cap,
                         "This app would like permission to track you across apps and websites owned by other companies.");
    }
}

static void att_consider_window(void *win, int base_score, void **best_win, int *best_score) {
    void *sel_hidden = att_sel("isHidden");
    void *sel_root = att_sel("rootViewController");
    void *sel_key = att_sel("isKeyWindow");
    int score = base_score;

    if (!win || !sel_root || !att_responds(win, sel_root)) return;
    if (sel_hidden && att_responds(win, sel_hidden) && att_msg_bool(win, sel_hidden)) return;
    if (!att_msg_id(win, sel_root)) return;
    score += 1;
    if (sel_key && att_responds(win, sel_key) && att_msg_bool(win, sel_key)) score += 2;
    if (score > *best_score) {
        *best_score = score;
        *best_win = win;
    }
}

static void *att_find_presenter_vc(void) {
    void *app_cls = att_cls("UIApplication");
    void *sel_shared = att_sel("sharedApplication");
    void *app;
    void *best_win = NULL;
    int best_score = -1;

    if (!app_cls || !sel_shared || !att_responds(app_cls, sel_shared)) return NULL;
    app = att_msg_id(app_cls, sel_shared);
    if (!app) return NULL;

    /* 1. Scene-based UIWindowScene search (iOS 13+). */
    {
        void *sel_scenes = att_sel("connectedScenes");
        void *sel_all = att_sel("allObjects");
        void *sel_count = att_sel("count");
        void *sel_obj = att_sel("objectAtIndex:");
        void *sel_state = att_sel("activationState");
        void *sel_keywin = att_sel("keyWindow");
        void *sel_wins = att_sel("windows");

        if (sel_scenes && sel_all && sel_count && sel_obj && att_responds(app, sel_scenes)) {
            void *scenes = att_msg_id(app, sel_scenes);
            void *arr = (scenes && att_responds(scenes, sel_all)) ? att_msg_id(scenes, sel_all) : NULL;
            if (arr && att_responds(arr, sel_count) && att_responds(arr, sel_obj)) {
                uint64_t n = att_msg_u64(arr, sel_count);
                for (uint64_t i = 0; i < n && i < 16u; i++) {
                    void *scene = att_msg_id_u64(arr, sel_obj, i);
                    int s_score = 0;
                    if (!scene) continue;
                    if (sel_state && att_responds(scene, sel_state) &&
                        att_msg_i64(scene, sel_state) == 0 /* UISceneActivationStateForegroundActive */) {
                        s_score = 4;
                    }
                    if (sel_keywin && att_responds(scene, sel_keywin)) {
                        att_consider_window(att_msg_id(scene, sel_keywin), s_score + 2,
                                            &best_win, &best_score);
                    }
                    if (sel_wins && att_responds(scene, sel_wins)) {
                        void *wins = att_msg_id(scene, sel_wins);
                        if (wins && att_responds(wins, sel_count) && att_responds(wins, sel_obj)) {
                            uint64_t nw = att_msg_u64(wins, sel_count);
                            for (uint64_t j = 0; j < nw && j < 16u; j++) {
                                att_consider_window(att_msg_id_u64(wins, sel_obj, j), s_score,
                                                    &best_win, &best_score);
                            }
                        }
                    }
                }
            }
        }
    }

    /* 2. Legacy UIApplication keyWindow / windows fallback. */
    if (!best_win) {
        void *sel_keywin = att_sel("keyWindow");
        void *sel_wins = att_sel("windows");
        void *sel_count = att_sel("count");
        void *sel_obj = att_sel("objectAtIndex:");

        if (sel_keywin && att_responds(app, sel_keywin)) {
            att_consider_window(att_msg_id(app, sel_keywin), 2, &best_win, &best_score);
        }
        if (sel_wins && sel_count && sel_obj && att_responds(app, sel_wins)) {
            void *wins = att_msg_id(app, sel_wins);
            if (wins && att_responds(wins, sel_count) && att_responds(wins, sel_obj)) {
                uint64_t nw = att_msg_u64(wins, sel_count);
                for (uint64_t j = 0; j < nw && j < 16u; j++) {
                    att_consider_window(att_msg_id_u64(wins, sel_obj, j), 0,
                                        &best_win, &best_score);
                }
            }
        }
    }

    if (!best_win) return NULL;

    /* Walk from rootViewController to the topmost presented VC. */
    {
        void *sel_root = att_sel("rootViewController");
        void *sel_pres = att_sel("presentedViewController");
        void *sel_dism = att_sel("isBeingDismissed");
        void *sel_ing = att_sel("isBeingPresented");
        void *sel_view_loaded = att_sel("viewIfLoaded");
        void *sel_view = att_sel("view");
        void *sel_window = att_sel("window");
        void *vc = att_msg_id(best_win, sel_root);
        void *view = NULL;

        if (!vc) return NULL;
        for (int step = 0; step < 16 && sel_pres && att_responds(vc, sel_pres); step++) {
            void *next = att_msg_id(vc, sel_pres);
            if (!next || next == vc) break;
            vc = next;
        }
        if (sel_dism && att_responds(vc, sel_dism) && att_msg_bool(vc, sel_dism)) return NULL;
        if (sel_ing && att_responds(vc, sel_ing) && att_msg_bool(vc, sel_ing)) return NULL;
        if (sel_view_loaded && att_responds(vc, sel_view_loaded)) {
            view = att_msg_id(vc, sel_view_loaded);
        } else if (sel_view && att_responds(vc, sel_view)) {
            view = att_msg_id(vc, sel_view);
        }
        if (!view) return NULL;
        if (sel_window && att_responds(view, sel_window) && !att_msg_id(view, sel_window)) {
            return NULL;
        }
        return vc;
    }
}

static void att_alert_action_invoke(void *block, void *action) {
    const struct att_action_block *b = (const struct att_action_block *)block;
    (void)action;
    if (!b) return;
    if (b->decision_status == ATT_STATUS_AUTHORIZED) {
        att_log("[att] user tapped Allow -> Authorized (3)\n");
    } else {
        att_log("[att] user tapped Ask App Not to Track -> Denied (2)\n");
    }
    att_finish_prompt(b->request_gen, b->decision_status, 1);
}

static const struct att_action_block_desc g_att_action_desc = {
    0,
    sizeof(struct att_action_block),
    "v16@?0@\"UIAlertAction\"8",
    NULL
};

static int att_present_alert_on_vc(void *presenter, uint64_t gen) {
    void *alert_cls = att_cls("UIAlertController");
    void *action_cls = att_cls("UIAlertAction");
    void *sel_alert = att_sel("alertControllerWithTitle:message:preferredStyle:");
    void *sel_action = att_sel("actionWithTitle:style:handler:");
    void *sel_add = att_sel("addAction:");
    void *sel_present = att_sel("presentViewController:animated:completion:");
    char title_buf[320];
    char msg_buf[512];
    void *ns_title;
    void *ns_msg;
    void *ns_deny;
    void *ns_allow;
    void *alert;
    void *deny_action;
    void *allow_action;
    struct att_action_block deny_block;
    struct att_action_block allow_block;

    if (!presenter || !alert_cls || !action_cls || !att_ns_stack_block_isa ||
        !sel_alert || !sel_action || !sel_add || !sel_present || !att_p_objc_msgSend) {
        return 0;
    }
    if (!att_responds(presenter, sel_present)) return 0;

    att_build_prompt_strings(title_buf, sizeof(title_buf), msg_buf, sizeof(msg_buf));
    ns_title = att_nsstring(title_buf);
    ns_msg = att_nsstring(msg_buf);
    ns_deny = att_nsstring("Ask App Not to Track");
    ns_allow = att_nsstring("Allow");
    if (!ns_title || !ns_msg || !ns_deny || !ns_allow) return 0;

    alert = ((void *(*)(void *, void *, void *, void *, int64_t))att_p_objc_msgSend)(
        alert_cls, sel_alert, ns_title, ns_msg, 1 /* UIAlertControllerStyleAlert */);
    if (!alert) return 0;

    deny_block.isa = att_ns_stack_block_isa;
    deny_block.flags = 1 << 30 /* BLOCK_HAS_SIGNATURE */;
    deny_block.reserved = 0;
    deny_block.invoke = att_alert_action_invoke;
    deny_block.descriptor = &g_att_action_desc;
    deny_block.decision_status = ATT_STATUS_DENIED;
    deny_block.request_gen = gen;

    allow_block.isa = att_ns_stack_block_isa;
    allow_block.flags = 1 << 30 /* BLOCK_HAS_SIGNATURE */;
    allow_block.reserved = 0;
    allow_block.invoke = att_alert_action_invoke;
    allow_block.descriptor = &g_att_action_desc;
    allow_block.decision_status = ATT_STATUS_AUTHORIZED;
    allow_block.request_gen = gen;

    deny_action = ((void *(*)(void *, void *, void *, int64_t, void *))att_p_objc_msgSend)(
        action_cls, sel_action, ns_deny, 0 /* UIAlertActionStyleDefault */, &deny_block);
    allow_action = ((void *(*)(void *, void *, void *, int64_t, void *))att_p_objc_msgSend)(
        action_cls, sel_action, ns_allow, 0 /* UIAlertActionStyleDefault */, &allow_block);
    if (!deny_action || !allow_action) return 0;

    att_msg_void_id(alert, sel_add, deny_action);
    att_msg_void_id(alert, sel_add, allow_action);
    ((void (*)(void *, void *, void *, uint8_t, void *))att_p_objc_msgSend)(
        presenter, sel_present, alert, 1 /* animated */, NULL);
    att_log("[att] presented native ATT permission alert\n");
    return 1;
}

/* Shared native permission prompt queue (tcc_hooks.c) so the ATT alert
 * never overlaps a Notifications / Location alert. Host tests may supply
 * their own definition; otherwise the ATT-local presenter is used. */
#ifdef ATT_HOST_TEST
extern int tcc_prompt_user_async(int kind, tcc_prompt_done_fn done, void *ctx) __attribute__((weak));
#define ATT_SHARED_PROMPT() (tcc_prompt_user_async != NULL)
#else
#define ATT_SHARED_PROMPT() 1
#endif

static uint64_t g_att_routed_gen;

static void att_shared_prompt_done(void *ctx, int choice) {
    uint64_t gen = (uint64_t)(uintptr_t)ctx;
    if (choice == TCC_CHOICE_ALLOW || choice == TCC_CHOICE_ONCE) {
        att_log("[att] user tapped Allow -> Authorized (3)\n");
        att_finish_prompt(gen, ATT_STATUS_AUTHORIZED, 1);
    } else if (choice == TCC_CHOICE_DENY) {
        att_log("[att] user tapped Ask App Not to Track -> Denied (2)\n");
        att_finish_prompt(gen, ATT_STATUS_DENIED, 1);
    } else {
        att_log("[att] shared prompt unavailable; resolving headless fallback (Denied)\n");
        att_finish_prompt(gen, ATT_STATUS_DENIED, 0);
    }
}

static void att_main_drive_prompt(void *ctx) {
    uint64_t gen = (uint64_t)(uintptr_t)ctx;
    uint64_t resolved = ATT_STATUS_NOT_DETERMINED;
    int active = 0;
    int route = 0;

    att_lock();
    if (g_att_prompt_active && g_att_prompt_gen == gen) {
        active = 1;
        resolved = g_att_status;
    }
    att_unlock();

    if (!active) return;
    if (resolved != ATT_STATUS_NOT_DETERMINED) {
        att_finish_prompt(gen, resolved, 0);
        return;
    }

    att_lock();
    if (g_att_routed_gen != gen) {
        g_att_routed_gen = gen;
        route = 1;
    }
    att_unlock();
    if (route && ATT_SHARED_PROMPT() &&
        tcc_prompt_user_async(TCC_PROMPT_TRACKING, att_shared_prompt_done, ctx) == 0) {
        return;
    }

    void *pool = att_pool_push();

    /* If UIKit alert classes or stack-block isa are absent (pure Foundation/CLI),
     * fall back immediately without waiting for a UI window that cannot appear. */
    if (!att_cls("UIApplication") || !att_cls("UIAlertController") ||
        !att_cls("UIAlertAction") || !att_cls("NSString") || !att_ns_stack_block_isa) {
        att_pool_pop(pool);
        att_log("[att] UIKit alert unavailable; resolving headless fallback (Denied)\n");
        att_finish_prompt(gen, ATT_STATUS_DENIED, 0);
        return;
    }

    void *presenter = att_find_presenter_vc();
    if (presenter) {
        int presented = att_present_alert_on_vc(presenter, gen);
        att_pool_pop(pool);
        if (!presented) {
            att_log("[att] alert presentation failed; resolving fallback (Denied)\n");
            att_finish_prompt(gen, ATT_STATUS_DENIED, 0);
        }
        return;
    }

    att_pool_pop(pool);

    /* Presenter VC is not ready yet (e.g. called during didFinishLaunching).
     * Retry briefly on the main queue before falling back cleanly. */
    uint32_t budget_ms = att_wait_budget_ms();
    uint32_t max_retries = (budget_ms + ATT_RETRY_INTERVAL_MS - 1u) / ATT_RETRY_INTERVAL_MS;
    int schedule_retry = 0;

    att_lock();
    if (g_att_prompt_active && g_att_prompt_gen == gen &&
        g_att_retry_count < max_retries &&
        att_p_dispatch_after_f && att_p_dispatch_time && att_dispatch_main_q) {
        g_att_retry_count++;
        schedule_retry = 1;
    }
    att_unlock();

    if (schedule_retry) {
        uint64_t when = att_p_dispatch_time(0 /* DISPATCH_TIME_NOW */,
                                            (int64_t)ATT_RETRY_INTERVAL_MS * 1000000LL);
        att_p_dispatch_after_f(when, att_dispatch_main_q, (void *)(uintptr_t)gen,
                               (void (*)(void *))att_sign_fn((void *)att_main_drive_prompt));
        return;
    }

    att_log("[att] no presenter VC ready after wait; resolving headless fallback (Denied)\n");
    att_finish_prompt(gen, ATT_STATUS_DENIED, 0);
}

/* ------------------------------------------------------------------ */
/* Hook implementations                                                */
/* ------------------------------------------------------------------ */

static uint64_t att_hook_trackingAuthorizationStatus(void *cls, void *sel) {
    (void)cls;
    (void)sel;
    return att_get_effective_status();
}

static void att_hook_requestTrackingAuthorization(void *cls, void *sel, void *completion) {
    uint64_t st;
    uint64_t env_st = ATT_STATUS_NOT_DETERMINED;
    (void)cls;
    (void)sel;

    att_ensure_loaded();

    att_lock();
    st = g_att_status;
    att_unlock();

    if (st != ATT_STATUS_NOT_DETERMINED) {
        att_defer_completion(att_block_copy(completion), st);
        return;
    }

    /* Check IOSWINE_ATT_DEFAULT override (authorized / denied / restricted). */
    if (att_parse_default_env(&env_st)) {
        char uuid_copy[37];
        int has_uuid = 0;
        int persist = (env_st == ATT_STATUS_AUTHORIZED || env_st == ATT_STATUS_DENIED);
        uuid_copy[0] = '\0';

        att_lock();
        if (g_att_status != ATT_STATUS_NOT_DETERMINED) {
            env_st = g_att_status;
            persist = 0;
        } else if (persist) {
            g_att_status = env_st;
            g_att_loaded = 1;
            if (env_st == ATT_STATUS_AUTHORIZED && !g_att_has_uuid) {
                att_generate_uuid_v4(g_att_uuid);
                g_att_has_uuid = 1;
            }
            if (g_att_has_uuid) {
                att_memcpy(uuid_copy, g_att_uuid, 37);
                has_uuid = 1;
            }
        }
        att_unlock();

        if (persist) {
            (void)att_store_save(env_st, has_uuid ? uuid_copy : NULL);
        }
        att_defer_completion(att_block_copy(completion), env_st);
        return;
    }

    /* Status is NotDetermined and interactive mode is enabled. */
    void *copied = att_block_copy(completion);
    int start_prompt = 0;
    int already_resolved = 0;
    uint64_t resolved_st = ATT_STATUS_NOT_DETERMINED;
    uint64_t gen = 0;
    void *overflow_block = NULL;

    att_lock();
    if (g_att_status != ATT_STATUS_NOT_DETERMINED) {
        already_resolved = 1;
        resolved_st = g_att_status;
    } else {
        if (copied) {
            if (g_att_pending_count < ATT_MAX_PENDING) {
                g_att_pending[g_att_pending_count++] = copied;
            } else {
                overflow_block = copied;
            }
        }
        if (!g_att_prompt_active) {
            g_att_prompt_active = 1;
            g_att_prompt_gen++;
            g_att_retry_count = 0;
            gen = g_att_prompt_gen;
            start_prompt = 1;
        }
    }
    att_unlock();

    if (already_resolved) {
        att_defer_completion(copied, resolved_st);
        return;
    }
    if (overflow_block) {
        att_defer_completion(overflow_block, ATT_STATUS_DENIED);
    }
    if (!start_prompt) return;

    /* Drive the prompt from a later main-queue turn even on the main thread:
     * a failed presentation resolves Denied immediately, which must not
     * happen inside the caller's frame. */
    if (att_p_dispatch_async_f && att_dispatch_main_q) {
        att_p_dispatch_async_f(att_dispatch_main_q, (void *)(uintptr_t)gen,
                               (void (*)(void *))att_sign_fn((void *)att_main_drive_prompt));
        return;
    }
    att_log("[att] request without dispatch_async_f; resolving fallback (Denied)\n");
    att_finish_prompt(gen, ATT_STATUS_DENIED, 0);
}

static uint8_t att_hook_shouldEnforceTracking(void *cls, void *sel, int64_t *reason_code) {
    (void)cls;
    (void)sel;
    if (reason_code) *reason_code = 0;
    return 1;
}

static uint8_t att_hook_isAdvertisingTrackingEnabled(void *self, void *sel) {
    (void)self;
    (void)sel;
    return att_get_effective_status() == ATT_STATUS_AUTHORIZED ? 1 : 0;
}

static void *att_hook_advertisingIdentifier(void *self, void *sel) {
    char uuid_str[37];
    void *nsuuid_cls = att_cls("NSUUID");
    void *sel_alloc = att_sel("alloc");
    void *sel_init = att_sel("initWithUUIDString:");
    void *sel_autorelease = att_sel("autorelease");
    void *ns_str;
    void *obj;
    (void)self;
    (void)sel;

    if (att_get_effective_status() == ATT_STATUS_AUTHORIZED) {
        att_get_or_create_uuid(uuid_str);
    } else {
        att_memcpy(uuid_str, ATT_ZERO_UUID, 37);
    }

    if (!nsuuid_cls || !sel_alloc || !sel_init) return NULL;
    ns_str = att_nsstring(uuid_str);
    if (!ns_str) return NULL;
    obj = att_msg_id(nsuuid_cls, sel_alloc);
    if (!obj) return NULL;
    obj = att_msg_id_1(obj, sel_init, ns_str);
    if (obj && sel_autorelease && att_responds(obj, sel_autorelease)) {
        obj = att_msg_id(obj, sel_autorelease);
    }
    return obj;
}

/* ------------------------------------------------------------------ */
/* Lazy image-load watcher (lock-free Mach-O LC_ID_DYLIB check)        */
/* ------------------------------------------------------------------ */

static int att_mh_is_target_framework(const void *mh) {
    const uint8_t *base = (const uint8_t *)mh;
    if (!base || (((uintptr_t)base) & 3u) != 0) return 0;

    uint32_t magic;
    uint32_t ncmds;
    uint32_t sizeofcmds;
    att_memcpy(&magic, base, 4);
    if (magic != 0xfeedfacfu /* MH_MAGIC_64 */) return 0;
    att_memcpy(&ncmds, base + 16, 4);
    att_memcpy(&sizeofcmds, base + 20, 4);
    if (ncmds == 0 || ncmds > 512u || sizeofcmds < 8u || sizeofcmds > 131072u) return 0;

    uint32_t off = 32u; /* sizeof(struct mach_header_64) */
    uint32_t limit = 32u + sizeofcmds;
    for (uint32_t i = 0; i < ncmds; i++) {
        uint32_t cmd;
        uint32_t cmdsize;
        if (off + 8u > limit) break;
        att_memcpy(&cmd, base + off, 4);
        att_memcpy(&cmdsize, base + off + 4, 4);
        if (cmdsize < 8u || (cmdsize & 3u) != 0 || cmdsize > limit - off) break;
        if (cmd == 0x0du /* LC_ID_DYLIB */ && cmdsize >= 24u) {
            uint32_t name_off;
            att_memcpy(&name_off, base + off + 8, 4);
            if (name_off >= 24u && name_off < cmdsize) {
                const char *name = (const char *)(base + off + name_off);
                size_t max_len = (size_t)(cmdsize - name_off);
                size_t nlen = 0;
                while (nlen < max_len && name[nlen] != '\0') nlen++;
                if (att_ends_with(name, nlen, "/AppTrackingTransparency") ||
                    att_ends_with(name, nlen, "/AdSupport")) {
                    return 1;
                }
            }
            return 0;
        }
        off += cmdsize;
    }
    return 0;
}

static void att_async_reinstall_cb(void *ctx) {
    (void)ctx;
    __atomic_store_n(&g_att_reinstall_queued, 0, __ATOMIC_RELEASE);
    (void)att_tracking_install_hooks();
}

static void att_on_objc_load_image(const void *mh) {
    /* Runs under libobjc _runtimeLock: never call ObjC runtime here. */
    if (__atomic_load_n(&g_att_in_register, __ATOMIC_ACQUIRE)) return;
    if (__atomic_load_n(&g_att_hooks_pub, __ATOMIC_ACQUIRE) == ATT_HOOK_ALL) return;
    if (!att_mh_is_target_framework(mh)) return;
    if (!att_p_dispatch_async_f || !att_dispatch_main_q) return;
    if (__atomic_exchange_n(&g_att_reinstall_queued, 1, __ATOMIC_ACQ_REL) == 0) {
        att_p_dispatch_async_f(att_dispatch_main_q, NULL,
                               (void (*)(void *))att_sign_fn((void *)att_async_reinstall_cb));
    }
}

/* ------------------------------------------------------------------ */
/* Symbol resolution & hook installation                               */
/* ------------------------------------------------------------------ */

static int att_ensure_syms_locked(void) {
    if (g_att_syms_resolved) return 0;

    att_p_objc_getClass = (void *(*)(const char *))att_sign_fn(att_dlsym("objc_getClass"));
    att_p_sel_registerName = (void *(*)(const char *))att_sign_fn(att_dlsym("sel_registerName"));
    att_p_class_getClassMethod = (void *(*)(void *, void *))att_sign_fn(att_dlsym("class_getClassMethod"));
    att_p_class_getInstanceMethod = (void *(*)(void *, void *))att_sign_fn(att_dlsym("class_getInstanceMethod"));
    att_p_method_setImplementation = (void *(*)(void *, void *))att_sign_fn(att_dlsym("method_setImplementation"));
    att_p_objc_msgSend = att_sign_fn(att_dlsym("objc_msgSend"));

    if (!att_p_objc_getClass || !att_p_sel_registerName ||
        !att_p_class_getClassMethod || !att_p_class_getInstanceMethod ||
        !att_p_method_setImplementation || !att_p_objc_msgSend) {
        return -1;
    }

    /* Optional runtime helpers (graceful fallback if any are unavailable). */
    att_p_dispatch_async_f = (void (*)(void *, void *, void (*)(void *)))
        att_sign_fn(att_dlsym("dispatch_async_f"));
    att_p_dispatch_after_f = (void (*)(uint64_t, void *, void *, void (*)(void *)))
        att_sign_fn(att_dlsym("dispatch_after_f"));
    att_p_dispatch_time = (uint64_t (*)(uint64_t, int64_t))
        att_sign_fn(att_dlsym("dispatch_time"));
    att_dispatch_main_q = att_dlsym("_dispatch_main_q");

    att_p_Block_copy = (void *(*)(const void *))att_sign_fn(att_dlsym("_Block_copy"));
    att_p_Block_release = (void (*)(const void *))att_sign_fn(att_dlsym("_Block_release"));
    att_ns_stack_block_isa = att_dlsym("_NSConcreteStackBlock");

    att_p_pool_push = (void *(*)(void))att_sign_fn(att_dlsym("objc_autoreleasePoolPush"));
    att_p_pool_pop = (void (*)(void *))att_sign_fn(att_dlsym("objc_autoreleasePoolPop"));
    att_p_objc_addLoadImageFunc = (void (*)(void (*)(const void *)))
        att_sign_fn(att_dlsym("objc_addLoadImageFunc"));

    /* Without libdispatch every completion would run synchronously; leave
     * Apple's implementation in place instead (W13 L2). */
    if (!att_p_dispatch_async_f || !att_dispatch_main_q) return -1;

    g_att_syms_resolved = 1;
    return 0;
}

static void att_swizzle_one(unsigned bit, const char *cls_name, int is_class_method,
                            const char *sel_name, void *imp) {
    if (g_att_hooks & bit) return;
    void *cls = att_p_objc_getClass(cls_name);
    if (!cls) return;
    void *sel = att_p_sel_registerName(sel_name);
    if (!sel) return;
    void *m = is_class_method
                  ? att_p_class_getClassMethod(cls, sel)
                  : att_p_class_getInstanceMethod(cls, sel);
    if (!m) return;
    if (!att_p_method_setImplementation(m, att_sign_fn(imp))) return;
    g_att_hooks |= bit;
    __atomic_store_n(&g_att_hooks_pub, g_att_hooks, __ATOMIC_RELEASE);
}

int att_tracking_install_hooks(void) {
    int register_watcher = 0;
    void (*add_load_fn)(void (*)(const void *)) = NULL;
    unsigned before;
    unsigned after;

    if (att_streq1(att_getenv("IOSWINE_NO_ATT"), '1')) {
        att_log("[att] hooks disabled by IOSWINE_NO_ATT=1\n");
        return -1;
    }

    if (__atomic_load_n(&g_att_hooks_pub, __ATOMIC_ACQUIRE) == ATT_HOOK_ALL) {
        return 0;
    }
    /* Non-blocking reentrancy guard: never spin-wait across dyld/libobjc calls
     * that may re-enter via ipc.c on the same thread. */
    if (__atomic_exchange_n(&g_att_installing, 1, __ATOMIC_ACQ_REL) != 0) {
        return __atomic_load_n(&g_att_hooks_pub, __ATOMIC_ACQUIRE) != 0 ? 0 : -1;
    }

    if (att_ensure_syms_locked() != 0) {
        __atomic_store_n(&g_att_installing, 0, __ATOMIC_RELEASE);
        return -1;
    }

    before = g_att_hooks;
    att_swizzle_one(ATT_HOOK_TM_STATUS, "ATTrackingManager", 1,
                    "trackingAuthorizationStatus",
                    (void *)att_hook_trackingAuthorizationStatus);
    att_swizzle_one(ATT_HOOK_TM_INTERNAL_STATUS, "ATTrackingManager", 1,
                    "_trackingAuthorizationStatus",
                    (void *)att_hook_trackingAuthorizationStatus);
    att_swizzle_one(ATT_HOOK_TM_REQUEST, "ATTrackingManager", 1,
                    "requestTrackingAuthorizationWithCompletionHandler:",
                    (void *)att_hook_requestTrackingAuthorization);
    att_swizzle_one(ATT_HOOK_ENFORCEMENT, "ATTrackingEnforcementManager", 1,
                    "shouldEnforceTrackingWithReasonCode:",
                    (void *)att_hook_shouldEnforceTracking);
    att_swizzle_one(ATT_HOOK_AS_ID, "ASIdentifierManager", 0,
                    "advertisingIdentifier",
                    (void *)att_hook_advertisingIdentifier);
    att_swizzle_one(ATT_HOOK_AS_ENABLED, "ASIdentifierManager", 0,
                    "isAdvertisingTrackingEnabled",
                    (void *)att_hook_isAdvertisingTrackingEnabled);
    after = g_att_hooks;

    if (after != ATT_HOOK_ALL && !g_att_load_watcher_registered && att_p_objc_addLoadImageFunc) {
        g_att_load_watcher_registered = 1;
        register_watcher = 1;
        add_load_fn = att_p_objc_addLoadImageFunc;
    }
    __atomic_store_n(&g_att_installing, 0, __ATOMIC_RELEASE);

    if (after != before) {
        if ((after & ATT_HOOK_TM_REQUEST) && !(before & ATT_HOOK_TM_REQUEST)) {
            att_log("[att] ATTrackingManager hooks installed\n");
        }
        if ((after & ATT_HOOK_AS_ID) && !(before & ATT_HOOK_AS_ID)) {
            att_log("[att] ASIdentifierManager hooks installed\n");
        }
    }

    if (register_watcher && add_load_fn) {
        __atomic_store_n(&g_att_in_register, 1, __ATOMIC_RELEASE);
        add_load_fn((void (*)(const void *))att_sign_fn((void *)att_on_objc_load_image));
        __atomic_store_n(&g_att_in_register, 0, __ATOMIC_RELEASE);
    }

    return after != 0 ? 0 : -1;
}

unsigned att_tracking_installed_mask(void) {
    return __atomic_load_n(&g_att_hooks_pub, __ATOMIC_ACQUIRE);
}

/* ------------------------------------------------------------------ */
/* Host-test helpers                                                   */
/* ------------------------------------------------------------------ */

#ifdef ATT_HOST_TEST
void att_tracking_test_configure(const att_ops_t *ops) {
    att_lock();
    g_att_ops = ops;
    att_p_objc_getClass = NULL;
    att_p_sel_registerName = NULL;
    att_p_class_getClassMethod = NULL;
    att_p_class_getInstanceMethod = NULL;
    att_p_method_setImplementation = NULL;
    att_p_objc_msgSend = NULL;
    att_p_dispatch_async_f = NULL;
    att_p_dispatch_after_f = NULL;
    att_p_dispatch_time = NULL;
    att_dispatch_main_q = NULL;
    att_p_Block_copy = NULL;
    att_p_Block_release = NULL;
    att_ns_stack_block_isa = NULL;
    att_p_pool_push = NULL;
    att_p_pool_pop = NULL;
    att_p_objc_addLoadImageFunc = NULL;
    g_att_syms_resolved = 0;
    g_att_hooks = 0;
    __atomic_store_n(&g_att_hooks_pub, 0, __ATOMIC_RELEASE);
    g_att_load_watcher_registered = 0;
    __atomic_store_n(&g_att_in_register, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_att_reinstall_queued, 0, __ATOMIC_RELEASE);
    g_att_loaded = 0;
    g_att_status = ATT_STATUS_NOT_DETERMINED;
    g_att_uuid[0] = '\0';
    g_att_has_uuid = 0;
    g_att_prompt_active = 0;
    g_att_prompt_gen = 0;
    g_att_routed_gen = 0;
    g_att_retry_count = 0;
    for (unsigned i = 0; i < ATT_MAX_PENDING; i++) g_att_pending[i] = NULL;
    g_att_pending_count = 0;
    att_unlock();
}

void att_tracking_test_reset(void) {
    att_tracking_test_configure(g_att_ops);
}

void att_tracking_test_reset_memory_state(void) {
    att_lock();
    g_att_loaded = 0;
    g_att_status = ATT_STATUS_NOT_DETERMINED;
    g_att_uuid[0] = '\0';
    g_att_has_uuid = 0;
    g_att_prompt_active = 0;
    g_att_retry_count = 0;
    for (unsigned i = 0; i < ATT_MAX_PENDING; i++) g_att_pending[i] = NULL;
    g_att_pending_count = 0;
    att_unlock();
}

uint64_t att_tracking_test_get_status(void) {
    uint64_t st;
    att_lock();
    st = g_att_status;
    att_unlock();
    return st;
}

int att_tracking_test_get_uuid(char out[37]) {
    int has;
    att_lock();
    has = g_att_has_uuid;
    if (has && out) att_memcpy(out, g_att_uuid, 37);
    att_unlock();
    return has;
}

int att_tracking_test_prompt_active(void) {
    int a;
    att_lock();
    a = g_att_prompt_active;
    att_unlock();
    return a;
}

unsigned att_tracking_test_pending_count(void) {
    unsigned n;
    att_lock();
    n = g_att_pending_count;
    att_unlock();
    return n;
}

void *att_tracking_test_hook_imp(unsigned hook_bit) {
    if (!(att_tracking_installed_mask() & hook_bit)) return NULL;
    switch (hook_bit) {
    case ATT_HOOK_TM_STATUS:
    case ATT_HOOK_TM_INTERNAL_STATUS:
        return (void *)att_hook_trackingAuthorizationStatus;
    case ATT_HOOK_TM_REQUEST:
        return (void *)att_hook_requestTrackingAuthorization;
    case ATT_HOOK_ENFORCEMENT:
        return (void *)att_hook_shouldEnforceTracking;
    case ATT_HOOK_AS_ID:
        return (void *)att_hook_advertisingIdentifier;
    case ATT_HOOK_AS_ENABLED:
        return (void *)att_hook_isAdvertisingTrackingEnabled;
    default:
        return NULL;
    }
}

void att_tracking_test_simulate_image_load(const void *mh) {
    att_on_objc_load_image(mh);
}
#endif /* ATT_HOST_TEST */
