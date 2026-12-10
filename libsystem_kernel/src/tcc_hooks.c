/*
 * tcc_hooks.c - unified permission / attestation hooks (Wave 13).
 *
 * Answers DeviceCheck, App Attest, UserNotifications, remote notification
 * registration, AVFoundation capture / record permission,
 * LocalAuthentication, Contacts, EventKit and StoreKit's canMakePayments
 * locally. On 23G90 these frameworks talk to daemons we do not provide
 * (tccd, devicecheckd, usernotifications, coreauthd, contactsd,
 * calaccessd, storekitd). Some reply with an error, but several drop the
 * reply, and the app then waits forever (the Reddit post-OAuth spinner
 * is DCDevice.generateToken).
 *
 * Every completion is copied with _Block_copy, handed to dispatch_async_f
 * and released after the call, also on the second and later calls. The
 * hooks are installed only when dispatch_async_f, a queue, _Block_copy
 * and _Block_release all resolve, so no completion runs in the caller's
 * frame.
 *
 * Freestanding C11, no libc, no __thread, no function-pointer tables in
 * static data. Deferred contexts come from a fixed pool with a malloc
 * fallback.
 */
#if defined(TCC_HOST_TEST) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#include "tcc_hooks.h"
#include "lsk_klock.h"

#ifdef TCC_HOST_TEST
#include <errno.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sched.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>
#else
#include "container.h"
#include "linux.h"
#if __has_feature(ptrauth_calls)
#include <ptrauth.h>
#endif
extern const char *lsk_getenv(const char *name);
#endif

/* dyld4::gAPIs in libdyld, pinned 23G90 cache (same as att_tracking.c). */
#define TCC_GAPIS_ADDR     0x1ec954040ULL
#define TCC_GAPIS_OBJ_DISC 0x63faULL
#define TCC_SLOT_DLSYM     16ULL
#define TCC_DIV_DLSYM      0x839dULL

#define TCC_POOL_SLOTS 64u

/* ------------------------------------------------------------------ */
/* Block ABI                                                           */
/* ------------------------------------------------------------------ */

struct tcc_block {
#if __has_feature(ptrauth_calls)
    void *__ptrauth_objc_isa_pointer isa;
#else
    void *isa;
#endif
    int32_t flags;
    int32_t reserved;
#if __has_feature(ptrauth_calls)
    void (*__ptrauth(ptrauth_key_asia, 1, 0) invoke)(void);
#else
    void (*invoke)(void);
#endif
    const void *descriptor;
};
_Static_assert(offsetof(struct tcc_block, invoke) == 16, "block invoke offset");

/* ------------------------------------------------------------------ */
/* Resolved runtime symbols                                            */
/* ------------------------------------------------------------------ */

static void *(*tcc_p_objc_getClass)(const char *name);
static void *(*tcc_p_sel_registerName)(const char *name);
static void *(*tcc_p_class_getClassMethod)(void *cls, void *sel);
static void *(*tcc_p_class_getInstanceMethod)(void *cls, void *sel);
static void *(*tcc_p_method_setImplementation)(void *method, void *imp);
static void *tcc_p_objc_msgSend;
static void (*tcc_p_dispatch_async_f)(void *queue, void *ctx, void (*work)(void *));
static void *tcc_main_q;
static void *tcc_global_q;
static void *(*tcc_p_Block_copy)(const void *block);
static void (*tcc_p_Block_release)(const void *block);
static void *(*tcc_p_pool_push)(void);
static void (*tcc_p_pool_pop)(void *pool);
static void *(*tcc_p_malloc)(size_t n);
static void (*tcc_p_free)(void *p);
static void (*tcc_p_objc_addLoadImageFunc)(void (*func)(const void *mh));
static void (*tcc_p_dispatch_after_f)(uint64_t when, void *queue, void *ctx, void (*work)(void *));
static uint64_t (*tcc_p_dispatch_time)(uint64_t when, int64_t delta);
static void *tcc_stack_block_isa;

static int g_tcc_syms_resolved;
static uint64_t g_tcc_hooks;
static uint64_t g_tcc_hooks_pub;
static int g_tcc_watcher_registered;
static int g_tcc_in_register;
static int g_tcc_reinstall_queued;
static volatile int g_tcc_installing;

#ifdef TCC_HOST_TEST
static const tcc_ops_t *g_tcc_ops;
#endif

/* ------------------------------------------------------------------ */
/* Deferred callback contexts                                          */
/* ------------------------------------------------------------------ */

enum {
    TCC_K_BOOL,        /* block(NO) */
    TCC_K_BOOL_NIL,    /* block(NO, nil) */
    TCC_K_BOOL_ERR,    /* block(NO, error) */
    TCC_K_NIL_ERR,     /* block(nil, error) */
    TCC_K_NIL,         /* block(nil) */
    TCC_K_SETTINGS,    /* block(UNNotificationSettings, Denied) */
    TCC_K_EMPTY_ARRAY, /* block(@[]) */
    TCC_K_APNS_FAIL    /* app.delegate didFailToRegisterForRemoteNotificationsWithError: */
};

typedef struct {
    int kind;
    int pool_slot; /* -1 when malloc'd */
    void *block;   /* _Block_copy'd */
    void *target;  /* retained */
    const char *domain;
    int64_t code;
    int granted;   /* reply YES (user tapped Allow) */
} tcc_ctx;

static tcc_ctx g_tcc_pool[TCC_POOL_SLOTS];
static int g_tcc_pool_used[TCC_POOL_SLOTS];
static unsigned g_tcc_ctx_live;

/* ------------------------------------------------------------------ */
/* Platform glue                                                       */
/* ------------------------------------------------------------------ */

static size_t tcc_strlen(const char *s) {
    size_t n = 0;
    while (s && s[n]) n++;
    return n;
}

static int tcc_ends_with(const char *s, size_t slen, const char *suffix) {
    size_t n = tcc_strlen(suffix);
    if (slen < n) return 0;
    for (size_t i = 0; i < n; i++) {
        if (s[slen - n + i] != suffix[i]) return 0;
    }
    return 1;
}

static void tcc_log(const char *s) {
    size_t n = tcc_strlen(s);
#ifdef TCC_HOST_TEST
    if (g_tcc_ops && g_tcc_ops->log_fn) g_tcc_ops->log_fn(s, n);
#elif defined(__aarch64__)
    (void)sys_write(2, s, n);
#else
    (void)n;
#endif
}

static const char *tcc_getenv(const char *name) {
#ifdef TCC_HOST_TEST
    return (g_tcc_ops && g_tcc_ops->getenv_fn) ? g_tcc_ops->getenv_fn(name) : NULL;
#elif defined(__aarch64__)
    return lsk_getenv(name);
#else
    (void)name;
    return NULL;
#endif
}

static void *tcc_sign_fn(void *p) {
    if (!p) return NULL;
#if defined(__aarch64__) && !defined(TCC_HOST_TEST)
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

#if defined(__aarch64__) && !defined(TCC_HOST_TEST)
static __attribute__((noinline)) void *tcc_gapis_call2(uint64_t slot, uint64_t div,
                                                       uint64_t arg1, uint64_t arg2) {
    uint64_t obj = *(volatile uint64_t *)TCC_GAPIS_ADDR;
    uint64_t vt;
    uint64_t obj_div;
    uint64_t slot_addr;
    uint64_t fn;
    uint64_t fn_div;
    if (!obj) return NULL;
    vt = *(volatile uint64_t *)obj;
    obj_div = (obj & 0x0000ffffffffffffULL) | (TCC_GAPIS_OBJ_DISC << 48);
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

static void *tcc_dlsym(const char *name) {
#ifdef TCC_HOST_TEST
    return (g_tcc_ops && g_tcc_ops->dlsym_fn) ? g_tcc_ops->dlsym_fn(name) : NULL;
#elif defined(__aarch64__)
    return tcc_gapis_call2(TCC_SLOT_DLSYM, TCC_DIV_DLSYM,
                           (uint64_t)(intptr_t)-2 /* RTLD_DEFAULT */, (uint64_t)name);
#else
    (void)name;
    return NULL;
#endif
}

static void tcc_yield(void) {
#ifdef TCC_HOST_TEST
    sched_yield();
#elif defined(__aarch64__)
    (void)sys0(SYS_sched_yield);
#endif
}

/* ------------------------------------------------------------------ */
/* Objective-C helpers                                                 */
/* ------------------------------------------------------------------ */

static void *tcc_sel(const char *name) {
    return tcc_p_sel_registerName ? tcc_p_sel_registerName(name) : NULL;
}

static void *tcc_msg_id(void *obj, const char *sel_name) {
    void *sel = tcc_sel(sel_name);
    if (!obj || !sel) return NULL;
    return ((void *(*)(void *, void *))tcc_p_objc_msgSend)(obj, sel);
}

static int tcc_responds(void *obj, void *sel) {
    void *rsel = tcc_sel("respondsToSelector:");
    if (!obj || !sel || !rsel) return 0;
    return ((uint8_t (*)(void *, void *, void *))tcc_p_objc_msgSend)(obj, rsel, sel) ? 1 : 0;
}

static void *tcc_nsstring(const char *utf8) {
    void *cls = tcc_p_objc_getClass("NSString");
    void *sel = tcc_sel("stringWithUTF8String:");
    if (!cls || !sel) return NULL;
    return ((void *(*)(void *, void *, const char *))tcc_p_objc_msgSend)(cls, sel, utf8);
}

/* Autoreleased NSError. */
static void *tcc_error(const char *domain, int64_t code) {
    void *cls = tcc_p_objc_getClass("NSError");
    void *sel = tcc_sel("errorWithDomain:code:userInfo:");
    void *dom = tcc_nsstring(domain);
    if (!cls || !sel || !dom) return NULL;
    return ((void *(*)(void *, void *, void *, int64_t, void *))tcc_p_objc_msgSend)(
        cls, sel, dom, code, NULL);
}

static void *tcc_retain(void *obj) {
    return obj ? tcc_msg_id(obj, "retain") : NULL;
}

static void tcc_release(void *obj) {
    void *sel = tcc_sel("release");
    if (obj && sel) ((void (*)(void *, void *))tcc_p_objc_msgSend)(obj, sel);
}

static int64_t tcc_un_status_now(void);

static void *tcc_un_settings(void) {
    void *cls = tcc_p_objc_getClass("UNNotificationSettings");
    void *obj;
    if (!cls) return NULL;
    if (tcc_responds(cls, tcc_sel("emptySettings"))) {
        obj = tcc_msg_id(cls, "emptySettings");
        if (obj) return obj;
    }
    obj = tcc_msg_id(tcc_msg_id(cls, "alloc"), "init");
    if (!obj) return NULL;
    {
        void *setter = tcc_sel("setAuthorizationStatus:");
        if (tcc_responds(obj, setter)) {
            ((void (*)(void *, void *, int64_t))tcc_p_objc_msgSend)(obj, setter, tcc_un_status_now());
        }
    }
    return tcc_msg_id(obj, "autorelease");
}

/* ------------------------------------------------------------------ */
/* Deferred delivery                                                   */
/* ------------------------------------------------------------------ */

static tcc_ctx *tcc_ctx_alloc(void) {
    for (unsigned i = 0; i < TCC_POOL_SLOTS; i++) {
        if (!__atomic_exchange_n(&g_tcc_pool_used[i], 1, __ATOMIC_ACQ_REL)) {
            g_tcc_pool[i].pool_slot = (int)i;
            __atomic_add_fetch(&g_tcc_ctx_live, 1, __ATOMIC_ACQ_REL);
            return &g_tcc_pool[i];
        }
    }
    if (tcc_p_malloc) {
        tcc_ctx *c = (tcc_ctx *)tcc_p_malloc(sizeof(tcc_ctx));
        if (c) {
            c->pool_slot = -1;
            __atomic_add_fetch(&g_tcc_ctx_live, 1, __ATOMIC_ACQ_REL);
            return c;
        }
    }
    return NULL;
}

static void tcc_ctx_free(tcc_ctx *c) {
    __atomic_sub_fetch(&g_tcc_ctx_live, 1, __ATOMIC_ACQ_REL);
    if (c->pool_slot >= 0) {
        __atomic_store_n(&g_tcc_pool_used[c->pool_slot], 0, __ATOMIC_RELEASE);
    } else if (tcc_p_free) {
        tcc_p_free(c);
    }
}

static void tcc_run(const tcc_ctx *c) {
    const struct tcc_block *b = (const struct tcc_block *)c->block;
    void (*inv)(void) = b ? b->invoke : NULL;
    switch (c->kind) {
    case TCC_K_BOOL:
        if (inv) ((void (*)(const void *, _Bool))inv)(b, c->granted ? 1 : 0);
        break;
    case TCC_K_BOOL_NIL:
        if (inv) ((void (*)(const void *, _Bool, void *))inv)(b, c->granted ? 1 : 0, NULL);
        break;
    case TCC_K_BOOL_ERR:
        if (inv) ((void (*)(const void *, _Bool, void *))inv)(b, 0, tcc_error(c->domain, c->code));
        break;
    case TCC_K_NIL_ERR:
        if (inv) ((void (*)(const void *, void *, void *))inv)(b, NULL, tcc_error(c->domain, c->code));
        break;
    case TCC_K_NIL:
        if (inv) ((void (*)(const void *, void *))inv)(b, NULL);
        break;
    case TCC_K_SETTINGS:
        if (inv) ((void (*)(const void *, void *))inv)(b, tcc_un_settings());
        break;
    case TCC_K_EMPTY_ARRAY:
        if (inv) {
            void *cls = tcc_p_objc_getClass("NSArray");
            ((void (*)(const void *, void *))inv)(b, cls ? tcc_msg_id(cls, "array") : NULL);
        }
        break;
    case TCC_K_APNS_FAIL: {
        void *delegate = tcc_retain(tcc_msg_id(c->target, "delegate"));
        void *sel = tcc_sel("application:didFailToRegisterForRemoteNotificationsWithError:");
        if (delegate && tcc_responds(delegate, sel)) {
            ((void (*)(void *, void *, void *, void *))tcc_p_objc_msgSend)(
                delegate, sel, c->target, tcc_error(c->domain, c->code));
        }
        tcc_release(delegate);
        break;
    }
    default:
        break;
    }
}

static void tcc_deliver_cb(void *ctx) {
    tcc_ctx *c = (tcc_ctx *)ctx;
    void *pool = tcc_p_pool_push ? tcc_p_pool_push() : NULL;
    tcc_run(c);
    if (c->block) tcc_p_Block_release(c->block);
    tcc_release(c->target);
    if (pool && tcc_p_pool_pop) tcc_p_pool_pop(pool);
    tcc_ctx_free(c);
}

/* Consumes nothing from the caller: copies block, retains target. */
static void tcc_defer_g(int kind, void *block, void *target, const char *domain, int64_t code,
                        int on_main, int granted) {
    tcc_ctx *c;
    if (kind != TCC_K_APNS_FAIL && !block) return;
    c = tcc_ctx_alloc();
    if (!c) {
        /* Pool and malloc exhausted: wait for an in-flight callback to
         * return its slot instead of running in the caller's frame. */
        tcc_log("[tcc] callback pool exhausted; waiting for a slot\n");
        while (!(c = tcc_ctx_alloc())) tcc_yield();
    }
    c->kind = kind;
    c->block = block ? tcc_p_Block_copy(block) : NULL;
    c->target = tcc_retain(target);
    c->domain = domain;
    c->code = code;
    c->granted = granted;
    if (!on_main && tcc_p_dispatch_after_f && tcc_p_dispatch_time) {
        /* Keep background completions strictly after the caller returns on
         * multicore devices, matching iOS's async XPC hop to usernoted/tccd. */
        tcc_p_dispatch_after_f(tcc_p_dispatch_time(0, 1000000LL), tcc_global_q, c,
                               (void (*)(void *))tcc_sign_fn((void *)tcc_deliver_cb));
    } else {
        tcc_p_dispatch_async_f(on_main ? tcc_main_q : tcc_global_q, c,
                               (void (*)(void *))tcc_sign_fn((void *)tcc_deliver_cb));
    }
}

static void tcc_defer(int kind, void *block, void *target, const char *domain, int64_t code,
                      int on_main) {
    tcc_defer_g(kind, block, target, domain, code, on_main, 0);
}

/* ------------------------------------------------------------------ */
/* Native iOS permission prompts (W15)                                 */
/* ------------------------------------------------------------------ */

#define TCC_PROMPT_RETRY_MS    100
#define TCC_PROMPT_RETRY_MAX   40u /* ~4 s for the first window to appear */
#define TCC_CHOICES_FILE_MAX   512u

#ifdef TCC_HOST_TEST
#define TCC_O_RDONLY    O_RDONLY
#define TCC_O_WRONLY    O_WRONLY
#define TCC_O_CREAT     O_CREAT
#define TCC_O_EXCL      O_EXCL
#define TCC_O_NONBLOCK  O_NONBLOCK
#define TCC_O_DIRECTORY O_DIRECTORY
#define TCC_O_NOFOLLOW  O_NOFOLLOW
#define TCC_O_CLOEXEC   O_CLOEXEC
#define TCC_AT_FDCWD    AT_FDCWD
#else
#define TCC_O_RDONLY    0
#define TCC_O_WRONLY    01
#define TCC_O_CREAT     0100
#define TCC_O_EXCL      0200
#define TCC_O_NONBLOCK  04000
#define TCC_O_DIRECTORY 040000
#define TCC_O_NOFOLLOW  0100000
#define TCC_O_CLOEXEC   02000000
#define TCC_AT_FDCWD    (-100)
#endif

typedef struct {
    int kind;
    tcc_prompt_done_fn done;
    void *ctx;
} tcc_prompt_req;

/* UIAlertAction handler. UIAlertAction copies it, so the stack
 * instance in tcc_prompt_present only has to live for that call. */
struct tcc_action_block {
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
    const void *descriptor;
    int64_t choice;
    uint64_t gen;
};

struct tcc_action_block_desc {
    unsigned long reserved;
    unsigned long size;
    const char *signature;
    const void *layout;
};

static tcc_prompt_req g_tcc_q[TCC_PROMPT_QUEUE_CAP];
static unsigned g_tcc_q_head;
static unsigned g_tcc_q_len;
static int g_tcc_q_lock;
static int g_tcc_prompt_active;
static uint64_t g_tcc_prompt_gen;
static unsigned g_tcc_prompt_retries;
static tcc_prompt_req g_tcc_cur;
static int g_tcc_pump_queued;
static int g_tcc_choices[TCC_PROMPT_KIND_COUNT];
static int g_tcc_choices_loaded;

static void tcc_q_lock(void) {
    lsk_kenter();
    while (__atomic_exchange_n(&g_tcc_q_lock, 1, __ATOMIC_ACQUIRE)) tcc_yield();
}

static void tcc_q_unlock(void) {
    __atomic_store_n(&g_tcc_q_lock, 0, __ATOMIC_RELEASE);
    lsk_kexit();
}

static int tcc_streq(const char *a, const char *b) {
    if (!a || !b) return 0;
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

static int tcc_env_is(const char *name, const char *value) {
    return tcc_streq(tcc_getenv(name), value);
}

int tcc_prompt_dialogs_enabled(void) {
    if (tcc_env_is("IOSWINE_TCC_DIALOGS", "0")) return 0;
    if (tcc_env_is("IOSWINE_TCC_AUTO", "1")) return 0;
    if (!tcc_env_is("IOSWINE_TOUCH", "1")) return 0;
    if (!tcc_env_is("IOSWINE_CA_LAYERS", "1") && !tcc_env_is("IOSWINE_SNAPSHOT", "1")) return 0;
    if (!g_tcc_syms_resolved || !tcc_stack_block_isa) return 0;
    return 1;
}

/* ---- choice file ---- */

static const char *tcc_kind_name(int kind) {
    switch (kind) {
    case TCC_PROMPT_NOTIFICATIONS: return "notifications";
    case TCC_PROMPT_LOCATION:      return "location";
    case TCC_PROMPT_TRACKING:      return "tracking";
    case TCC_PROMPT_CAMERA:        return "camera";
    case TCC_PROMPT_MICROPHONE:    return "microphone";
    case TCC_PROMPT_PHOTOS:        return "photos";
    case TCC_PROMPT_CONTACTS:      return "contacts";
    case TCC_PROMPT_CALENDAR:      return "calendar";
    case TCC_PROMPT_REMINDERS:     return "reminders";
    case TCC_PROMPT_FACEID:        return "faceid";
    default:                       return NULL;
    }
}

/* Lines "<name>=<0|1>\n". Unknown or malformed lines are ignored. */
int tcc_choices_parse(const char *buf, size_t len, int out[TCC_PROMPT_KIND_COUNT]) {
    size_t pos = 0;
    int found = 0;
    for (int k = 0; k < TCC_PROMPT_KIND_COUNT; k++) out[k] = TCC_CHOICE_UNKNOWN;
    if (!buf) return 0;
    while (pos < len) {
        size_t start = pos, eq = (size_t)-1, end;
        while (pos < len && buf[pos] != '\n') {
            if (buf[pos] == '=' && eq == (size_t)-1) eq = pos;
            pos++;
        }
        end = pos;
        if (pos < len) pos++;
        if (eq == (size_t)-1 || end != eq + 2) continue;
        if (buf[eq + 1] != '0' && buf[eq + 1] != '1') continue;
        for (int k = 0; k < TCC_PROMPT_KIND_COUNT; k++) {
            const char *n = tcc_kind_name(k);
            size_t nl = tcc_strlen(n), i;
            if (nl != eq - start) continue;
            for (i = 0; i < nl && n[i] == buf[start + i]; i++) {}
            if (i == nl) {
                out[k] = buf[eq + 1] - '0';
                found++;
            }
        }
    }
    return found;
}

size_t tcc_choices_format(const int in[TCC_PROMPT_KIND_COUNT], char *buf, size_t cap) {
    size_t pos = 0;
    if (!buf || !cap) return 0;
    for (int k = 0; k < TCC_PROMPT_KIND_COUNT; k++) {
        const char *n = tcc_kind_name(k);
        size_t nl = tcc_strlen(n);
        if (in[k] != TCC_CHOICE_DENY && in[k] != TCC_CHOICE_ALLOW) continue;
        if (pos + nl + 3 >= cap) return 0;
        for (size_t i = 0; i < nl; i++) buf[pos++] = n[i];
        buf[pos++] = '=';
        buf[pos++] = (char)('0' + in[k]);
        buf[pos++] = '\n';
    }
    buf[pos] = '\0';
    return pos;
}

static const char *tcc_home(void) {
#ifdef TCC_HOST_TEST
    return (g_tcc_ops && g_tcc_ops->home_fn) ? g_tcc_ops->home_fn() : NULL;
#elif defined(__aarch64__)
    const char *home = container_home();
    if (!home || home[0] != '/' || !home[1]) return NULL;
    /* Never persist into the shared /var/mobile or /var/root fallback. */
    if ((tcc_streq(home, CONTAINER_HOME_MOBILE) || tcc_streq(home, CONTAINER_HOME_ROOT)) &&
        !tcc_getenv(CONTAINER_ENV_FIXED_HOME) && !tcc_getenv(CONTAINER_ENV_HOME)) {
        return NULL;
    }
    return home;
#else
    return NULL;
#endif
}

static int tcc_fs_openat(int dir, const char *name, int flags, int mode) {
#ifdef TCC_HOST_TEST
    int fd = openat(dir, name, flags, mode);
    return fd < 0 ? -errno : fd;
#elif defined(__aarch64__)
    long rc = sys4(SYS_openat, dir, name, flags, mode);
    return (int)rc;
#else
    (void)dir; (void)name; (void)flags; (void)mode;
    return -1;
#endif
}

static void tcc_fs_close(int fd) {
    if (fd < 0) return;
#ifdef TCC_HOST_TEST
    (void)close(fd);
#elif defined(__aarch64__)
    (void)sys1(SYS_close, fd);
#endif
}

static int tcc_fs_dir(int parent, const char *name, int create) {
    if (create) {
#ifdef TCC_HOST_TEST
        (void)mkdirat(parent, name, 0700);
#elif defined(__aarch64__)
        (void)sys3(SYS_mkdirat, parent, name, 0700);
#endif
    }
    return tcc_fs_openat(parent, name, TCC_O_RDONLY | TCC_O_DIRECTORY | TCC_O_NOFOLLOW | TCC_O_CLOEXEC, 0);
}

static int tcc_prefs_dir(int create) {
    const char *home = tcc_home();
    int root, lib, prefs;
    if (!home || home[0] != '/') return -1;
    root = tcc_fs_dir(TCC_AT_FDCWD, home, 0);
    if (root < 0) return -1;
    lib = tcc_fs_dir(root, "Library", create);
    tcc_fs_close(root);
    if (lib < 0) return -1;
    prefs = tcc_fs_dir(lib, "Preferences", create);
    tcc_fs_close(lib);
    return prefs;
}

static int tcc_read_choices(int dir, int choices[TCC_PROMPT_KIND_COUNT]) {
    char buf[TCC_CHOICES_FILE_MAX];
    size_t total = 0;
    int fd = tcc_fs_openat(dir, TCC_CHOICES_FILENAME, TCC_O_RDONLY | TCC_O_NOFOLLOW | TCC_O_NONBLOCK | TCC_O_CLOEXEC, 0);
    if (fd < 0 && fd != -2 /* ENOENT */) return -1;
    while (fd >= 0 && total < sizeof(buf)) {
#ifdef TCC_HOST_TEST
        long n = (long)read(fd, buf + total, sizeof(buf) - total);
        if (n < 0) n = -errno;
#elif defined(__aarch64__)
        long n = sys3(SYS_read, fd, buf + total, sizeof(buf) - total);
#else
        long n = -1;
#endif
        if (n == -4) continue;
        if (n < 0) { tcc_fs_close(fd); return -1; }
        if (!n) break;
        total += (size_t)n;
    }
    tcc_fs_close(fd);
    if (total == sizeof(buf)) return -1;
    (void)tcc_choices_parse(buf, total, choices);
    return 0;
}

static void tcc_choices_load_locked(void) {
    if (g_tcc_choices_loaded == 2) return;
    if (!g_tcc_choices_loaded) {
        for (int k = 0; k < TCC_PROMPT_KIND_COUNT; k++) g_tcc_choices[k] = TCC_CHOICE_UNKNOWN;
        g_tcc_choices_loaded = 1; /* memory initialized; disk may not be available yet */
    }
    int dir = tcc_prefs_dir(0);
    if (dir < 0) return;
    int disk[TCC_PROMPT_KIND_COUNT];
    if (!tcc_read_choices(dir, disk)) {
        for (int k = 0; k < TCC_PROMPT_KIND_COUNT; k++) {
            if (g_tcc_choices[k] == TCC_CHOICE_UNKNOWN) g_tcc_choices[k] = disk[k];
        }
        g_tcc_choices_loaded = 2;
    }
    tcc_fs_close(dir);
}

static void tcc_choices_save(int kind, int choice) {
    char buf[TCC_CHOICES_FILE_MAX];
    size_t len, off = 0;
    int disk[TCC_PROMPT_KIND_COUNT];
    int dir, fd, ok = 1;
    dir = tcc_prefs_dir(1);
    if (dir < 0) return;
    /* Each launcher/helper has its own in-memory choices. Merge just this
     * decision under the directory lock, then publish the whole file. */
    long rc;
#ifdef TCC_HOST_TEST
    do { rc = flock(dir, LOCK_EX); } while (rc < 0 && errno == EINTR);
#else
    do { rc = sys2(32 /* flock */, dir, 2 /* LOCK_EX */); } while (rc == -4);
#endif
    if (rc < 0 || tcc_read_choices(dir, disk)) goto close_dir;
    disk[kind] = choice;
    len = tcc_choices_format(disk, buf, sizeof(buf));
    if (!len) goto close_dir;
#ifdef TCC_HOST_TEST
    if (unlinkat(dir, TCC_CHOICES_FILENAME ".tmp", 0) && errno != ENOENT) goto close_dir;
#else
    rc = sys3(SYS_unlinkat, dir, TCC_CHOICES_FILENAME ".tmp", 0);
    if (rc < 0 && rc != -2) goto close_dir;
#endif
    fd = tcc_fs_openat(dir, TCC_CHOICES_FILENAME ".tmp",
                       TCC_O_WRONLY | TCC_O_CREAT | TCC_O_EXCL | TCC_O_NOFOLLOW | TCC_O_CLOEXEC, 0600);
    if (fd < 0) goto close_dir;
#ifdef TCC_HOST_TEST
    if (fchmod(fd, 0600) != 0) ok = 0;
#elif defined(__aarch64__)
    if (sys2(SYS_fchmod, fd, 0600) != 0) ok = 0;
#endif
    while (ok && off < len) {
#ifdef TCC_HOST_TEST
        long n = (long)write(fd, buf + off, len - off);
        if (n < 0) n = -errno;
#elif defined(__aarch64__)
        long n = sys3(SYS_write, fd, buf + off, len - off);
#else
        long n = -1;
#endif
        if (n == -4) continue;
        if (n <= 0) ok = 0;
        else off += (size_t)n;
    }
    tcc_fs_close(fd);
#ifdef TCC_HOST_TEST
    if (ok) ok = renameat(dir, TCC_CHOICES_FILENAME ".tmp", dir, TCC_CHOICES_FILENAME) == 0;
    if (!ok) (void)unlinkat(dir, TCC_CHOICES_FILENAME ".tmp", 0);
#elif defined(__aarch64__)
    if (ok) ok = sys4(SYS_renameat, dir, TCC_CHOICES_FILENAME ".tmp", dir, TCC_CHOICES_FILENAME) == 0;
    if (!ok) (void)sys3(SYS_unlinkat, dir, TCC_CHOICES_FILENAME ".tmp", 0);
#endif
close_dir:
    tcc_fs_close(dir);
}

int tcc_prompt_stored_choice(int kind) {
    int c;
    if (kind < 0 || kind >= TCC_PROMPT_KIND_COUNT) return TCC_CHOICE_UNKNOWN;
    tcc_q_lock();
    tcc_choices_load_locked();
    c = g_tcc_choices[kind];
    tcc_q_unlock();
    return c;
}

static void tcc_choice_record(int kind, int choice) {
    int persist = choice == TCC_CHOICE_DENY || choice == TCC_CHOICE_ALLOW;
    if (kind < 0 || kind >= TCC_PROMPT_KIND_COUNT) return;
    tcc_q_lock();
    tcc_choices_load_locked();
    /* "Allow Once" lasts for this process only. */
    g_tcc_choices[kind] = choice;
    tcc_q_unlock();
    if (persist) tcc_choices_save(kind, choice);
}

/* Value for a status getter: not determined / denied / allowed. The
 * headless answer is always `denied`, as before W15. */
static int64_t tcc_tri(int kind, int64_t not_determined, int64_t denied, int64_t allowed) {
    int c;
    if (!tcc_prompt_dialogs_enabled()) return denied;
    c = tcc_prompt_stored_choice(kind);
    if (c == TCC_CHOICE_UNKNOWN) return not_determined;
    return c == TCC_CHOICE_DENY ? denied : allowed;
}

static int64_t tcc_un_status_now(void) {
    return tcc_tri(TCC_PROMPT_NOTIFICATIONS, 0 /* NotDetermined */, TCC_UN_STATUS_DENIED,
                   2 /* Authorized */);
}

/* ---- alert text ---- */

typedef struct {
    const char *title_pre;  /* before the app name */
    const char *title_post; /* after the app name */
    const char *key1;       /* Info.plist usage description keys */
    const char *key2;
    const char *fallback_msg;
    const char *deny;
    const char *allow;
    const char *once;       /* optional third button */
} tcc_prompt_text;

#define TCC_LQ "\xE2\x80\x9C" /* “ */
#define TCC_RQ "\xE2\x80\x9D" /* ” */
#define TCC_AP "\xE2\x80\x99" /* ’ */
#define TCC_DONT_ALLOW "Don" TCC_AP "t Allow"

static int tcc_prompt_text_for(int kind, tcc_prompt_text *t) {
    t->key2 = NULL;
    t->fallback_msg = "";
    t->deny = TCC_DONT_ALLOW;
    t->allow = "Allow";
    t->once = NULL;
    t->title_pre = TCC_LQ;
    switch (kind) {
    case TCC_PROMPT_NOTIFICATIONS:
        t->title_post = TCC_RQ " Would Like to Send You Notifications";
        t->key1 = NULL;
        t->fallback_msg = "Notifications may include alerts, sounds, and icon badges. "
                          "These can be configured in Settings.";
        return 1;
    case TCC_PROMPT_LOCATION:
        t->title_pre = "Allow " TCC_LQ;
        t->title_post = TCC_RQ " to use your location?";
        t->key1 = "NSLocationWhenInUseUsageDescription";
        t->key2 = "NSLocationAlwaysAndWhenInUseUsageDescription";
        t->once = "Allow Once";
        t->allow = "Allow While Using App";
        return 1;
    case TCC_PROMPT_TRACKING:
        t->title_pre = "Allow " TCC_LQ;
        t->title_post = TCC_RQ " to track your activity across other companies" TCC_AP
                        " apps and websites?";
        t->key1 = "NSUserTrackingUsageDescription";
        t->deny = "Ask App Not to Track";
        return 1;
    case TCC_PROMPT_CAMERA:
        t->title_post = TCC_RQ " Would Like to Access the Camera";
        t->key1 = "NSCameraUsageDescription";
        t->allow = "OK";
        return 1;
    case TCC_PROMPT_MICROPHONE:
        t->title_post = TCC_RQ " Would Like to Access the Microphone";
        t->key1 = "NSMicrophoneUsageDescription";
        t->allow = "OK";
        return 1;
    case TCC_PROMPT_PHOTOS:
        t->title_post = TCC_RQ " Would Like to Access Your Photos";
        t->key1 = "NSPhotoLibraryUsageDescription";
        t->key2 = "NSPhotoLibraryAddUsageDescription";
        t->allow = "Allow Full Access";
        return 1;
    case TCC_PROMPT_CONTACTS:
        t->title_post = TCC_RQ " Would Like to Access Your Contacts";
        t->key1 = "NSContactsUsageDescription";
        return 1;
    case TCC_PROMPT_CALENDAR:
        t->title_post = TCC_RQ " Would Like to Access Your Calendar";
        t->key1 = "NSCalendarsFullAccessUsageDescription";
        t->key2 = "NSCalendarsUsageDescription";
        return 1;
    case TCC_PROMPT_REMINDERS:
        t->title_post = TCC_RQ " Would Like to Access Your Reminders";
        t->key1 = "NSRemindersFullAccessUsageDescription";
        t->key2 = "NSRemindersUsageDescription";
        return 1;
    case TCC_PROMPT_FACEID:
        t->title_pre = "Do you want to allow " TCC_LQ;
        t->title_post = TCC_RQ " to use Face ID?";
        t->key1 = "NSFaceIDUsageDescription";
        t->allow = "OK";
        return 1;
    default:
        return 0;
    }
}

static size_t tcc_append(char *buf, size_t pos, size_t cap, const char *s) {
    while (s && *s && pos + 1 < cap) buf[pos++] = *s++;
    buf[pos] = '\0';
    return pos;
}

/* Info.plist string (autoreleased NSString) or NULL. */
static void *tcc_info_string(void *bundle, const char *key) {
    void *sel = tcc_sel("objectForInfoDictionaryKey:");
    void *val, *len_sel = tcc_sel("length");
    if (!bundle || !key || !sel || !tcc_responds(bundle, sel)) return NULL;
    val = ((void *(*)(void *, void *, void *))tcc_p_objc_msgSend)(bundle, sel, tcc_nsstring(key));
    if (!val || !tcc_responds(val, len_sel)) return NULL;
    if (((uint64_t (*)(void *, void *))tcc_p_objc_msgSend)(val, len_sel) == 0) return NULL;
    return val;
}

static void tcc_prompt_strings(int kind, const tcc_prompt_text *t, void **title, void **msg) {
    char buf[384];
    size_t pos = 0;
    void *bundle_cls = tcc_p_objc_getClass("NSBundle");
    void *bundle = bundle_cls ? tcc_msg_id(bundle_cls, "mainBundle") : NULL;
    void *name = tcc_info_string(bundle, "CFBundleDisplayName");
    const char *name_utf8 = NULL;
    if (!name) name = tcc_info_string(bundle, "CFBundleName");
    if (name) name_utf8 = (const char *)tcc_msg_id(name, "UTF8String");
    if (!name_utf8 || !name_utf8[0]) name_utf8 = "This App";
    pos = tcc_append(buf, pos, sizeof(buf), t->title_pre);
    pos = tcc_append(buf, pos, sizeof(buf), name_utf8);
    (void)tcc_append(buf, pos, sizeof(buf), t->title_post);
    *title = tcc_nsstring(buf);
    *msg = NULL;
    if (t->key1) *msg = tcc_info_string(bundle, t->key1);
    if (!*msg && t->key2) *msg = tcc_info_string(bundle, t->key2);
    if (!*msg) *msg = tcc_nsstring(t->fallback_msg);
    (void)kind;
}

/* ---- presenter lookup ---- */

static void *tcc_msg_idx(void *obj, const char *sel_name, uint64_t i) {
    void *sel = tcc_sel(sel_name);
    if (!obj || !sel) return NULL;
    return ((void *(*)(void *, void *, uint64_t))tcc_p_objc_msgSend)(obj, sel, i);
}

static int tcc_msg_bool(void *obj, const char *sel_name) {
    void *sel = tcc_sel(sel_name);
    if (!obj || !sel || !tcc_responds(obj, sel)) return 0;
    return ((uint8_t (*)(void *, void *))tcc_p_objc_msgSend)(obj, sel) ? 1 : 0;
}

static uint64_t tcc_count(void *arr) {
    void *sel = tcc_sel("count");
    if (!arr || !sel || !tcc_responds(arr, sel)) return 0;
    return ((uint64_t (*)(void *, void *))tcc_p_objc_msgSend)(arr, sel);
}

static void tcc_consider_window(void *win, int score, void **best, int *best_score) {
    if (!win || tcc_msg_bool(win, "isHidden")) return;
    if (!tcc_responds(win, tcc_sel("rootViewController")) || !tcc_msg_id(win, "rootViewController")) return;
    if (tcc_msg_bool(win, "isKeyWindow")) score += 2;
    if (score > *best_score) {
        *best_score = score;
        *best = win;
    }
}

static void tcc_consider_windows(void *owner, int score, void **best, int *best_score) {
    void *wins;
    uint64_t n;
    if (!tcc_responds(owner, tcc_sel("windows"))) return;
    wins = tcc_msg_id(owner, "windows");
    n = tcc_count(wins);
    for (uint64_t j = 0; j < n && j < 16u; j++)
        tcc_consider_window(tcc_msg_idx(wins, "objectAtIndex:", j), score, best, best_score);
}

static void *tcc_find_presenter_vc(void) {
    void *app_cls = tcc_p_objc_getClass("UIApplication");
    void *app, *best = NULL, *vc, *view;
    int best_score = -1;
    if (!app_cls || !tcc_responds(app_cls, tcc_sel("sharedApplication"))) return NULL;
    app = tcc_msg_id(app_cls, "sharedApplication");
    if (!app) return NULL;
    if (tcc_responds(app, tcc_sel("connectedScenes"))) {
        void *all = tcc_msg_id(tcc_msg_id(app, "connectedScenes"), "allObjects");
        uint64_t n = tcc_count(all);
        for (uint64_t i = 0; i < n && i < 16u; i++) {
            void *scene = tcc_msg_idx(all, "objectAtIndex:", i);
            int s = 0;
            void *st_sel = tcc_sel("activationState");
            if (!scene) continue;
            if (tcc_responds(scene, st_sel) &&
                ((int64_t (*)(void *, void *))tcc_p_objc_msgSend)(scene, st_sel) == 0)
                s = 4; /* UISceneActivationStateForegroundActive */
            tcc_consider_windows(scene, s, &best, &best_score);
        }
    }
    if (!best) {
        if (tcc_responds(app, tcc_sel("keyWindow")))
            tcc_consider_window(tcc_msg_id(app, "keyWindow"), 1, &best, &best_score);
        tcc_consider_windows(app, 0, &best, &best_score);
    }
    if (!best) return NULL;
    vc = tcc_msg_id(best, "rootViewController");
    for (int step = 0; vc && step < 16 && tcc_responds(vc, tcc_sel("presentedViewController")); step++) {
        void *next = tcc_msg_id(vc, "presentedViewController");
        if (!next || next == vc) break;
        vc = next;
    }
    if (!vc) return NULL;
    if (tcc_msg_bool(vc, "isBeingDismissed") || tcc_msg_bool(vc, "isBeingPresented")) return NULL;
    view = tcc_responds(vc, tcc_sel("viewIfLoaded")) ? tcc_msg_id(vc, "viewIfLoaded")
                                                       : tcc_msg_id(vc, "view");
    if (!view) return NULL;
    if (tcc_responds(view, tcc_sel("window")) && !tcc_msg_id(view, "window")) return NULL;
    if (!tcc_responds(vc, tcc_sel("presentViewController:animated:completion:"))) return NULL;
    return vc;
}

/* ---- queue ---- */

static void tcc_prompt_finish(uint64_t gen, int choice, int record);
static void tcc_prompt_attempt_cb(void *ctx);

static void tcc_action_invoke(void *block, void *action) {
    const struct tcc_action_block *b = (const struct tcc_action_block *)block;
    (void)action;
    if (!b) return;
    tcc_log(b->choice == TCC_CHOICE_DENY ? "[tcc] prompt answered: Don't Allow\n"
                                         : "[tcc] prompt answered: Allow\n");
    tcc_prompt_finish(b->gen, (int)b->choice, 1);
}

static const struct tcc_action_block_desc g_tcc_action_desc = {
    0, sizeof(struct tcc_action_block), "v16@?0@\"UIAlertAction\"8", NULL
};

static void *tcc_make_action(void *action_cls, void *sel_action, const char *title,
                             int64_t choice, uint64_t gen) {
    struct tcc_action_block blk;
    void *ns = tcc_nsstring(title);
    if (!ns) return NULL;
    blk.isa = tcc_stack_block_isa;
    blk.flags = 1 << 30; /* BLOCK_HAS_SIGNATURE */
    blk.reserved = 0;
    blk.invoke = tcc_action_invoke;
    blk.descriptor = &g_tcc_action_desc;
    blk.choice = choice;
    blk.gen = gen;
    return ((void *(*)(void *, void *, void *, int64_t, void *))tcc_p_objc_msgSend)(
        action_cls, sel_action, ns, 0 /* UIAlertActionStyleDefault */, &blk);
}

/* 1 presented, 0 not possible right now (retry), -1 never possible. */
static int tcc_prompt_present(int kind, uint64_t gen) {
    tcc_prompt_text t;
    void *alert_cls = tcc_p_objc_getClass("UIAlertController");
    void *action_cls = tcc_p_objc_getClass("UIAlertAction");
    void *sel_alert = tcc_sel("alertControllerWithTitle:message:preferredStyle:");
    void *sel_action = tcc_sel("actionWithTitle:style:handler:");
    void *sel_add = tcc_sel("addAction:");
    void *sel_pref = tcc_sel("setPreferredAction:");
    void *sel_present = tcc_sel("presentViewController:animated:completion:");
    void *vc, *title, *msg, *alert, *deny, *allow, *once = NULL;
    if (!tcc_prompt_text_for(kind, &t)) return -1;
    if (!alert_cls || !action_cls || !sel_alert || !sel_action || !sel_add || !sel_present ||
        !tcc_stack_block_isa)
        return -1;
    vc = tcc_find_presenter_vc();
    if (!vc) return 0;
    tcc_prompt_strings(kind, &t, &title, &msg);
    if (!title || !msg) return -1;
    alert = ((void *(*)(void *, void *, void *, void *, int64_t))tcc_p_objc_msgSend)(
        alert_cls, sel_alert, title, msg, 1 /* UIAlertControllerStyleAlert */);
    if (!alert) return -1;
    deny = tcc_make_action(action_cls, sel_action, t.deny, TCC_CHOICE_DENY, gen);
    if (t.once) once = tcc_make_action(action_cls, sel_action, t.once, TCC_CHOICE_ONCE, gen);
    allow = tcc_make_action(action_cls, sel_action, t.allow, TCC_CHOICE_ALLOW, gen);
    if (!deny || !allow || (t.once && !once)) return -1;
    /* iOS order: Don't Allow, (Allow Once), Allow. */
    ((void (*)(void *, void *, void *))tcc_p_objc_msgSend)(alert, sel_add, deny);
    if (once) ((void (*)(void *, void *, void *))tcc_p_objc_msgSend)(alert, sel_add, once);
    ((void (*)(void *, void *, void *))tcc_p_objc_msgSend)(alert, sel_add, allow);
    if (sel_pref && tcc_responds(alert, sel_pref) && kind != TCC_PROMPT_TRACKING)
        ((void (*)(void *, void *, void *))tcc_p_objc_msgSend)(alert, sel_pref, allow);
    ((void (*)(void *, void *, void *, uint8_t, void *))tcc_p_objc_msgSend)(
        vc, sel_present, alert, 1, NULL);
    tcc_log("[tcc] presented native permission alert\n");
    return 1;
}

static void tcc_prompt_pump_cb(void *unused);

static void tcc_prompt_schedule_pump(void) {
    if (__atomic_exchange_n(&g_tcc_pump_queued, 1, __ATOMIC_ACQ_REL) == 0)
        tcc_p_dispatch_async_f(tcc_main_q, NULL, (void (*)(void *))tcc_sign_fn((void *)tcc_prompt_pump_cb));
}

static void tcc_prompt_finish(uint64_t gen, int choice, int record) {
    tcc_prompt_req r;
    tcc_q_lock();
    if (!g_tcc_prompt_active || g_tcc_prompt_gen != gen) {
        tcc_q_unlock();
        return;
    }
    r = g_tcc_cur;
    g_tcc_prompt_active = 0;
    tcc_q_unlock();
    if (record) tcc_choice_record(r.kind, choice);
    if (r.done) r.done(r.ctx, choice);
    tcc_prompt_schedule_pump();
}

static void tcc_prompt_attempt_cb(void *ctx) {
    uint64_t gen = (uint64_t)(uintptr_t)ctx;
    int kind, active, rc, c;
    void *pool;
    tcc_q_lock();
    active = g_tcc_prompt_active && g_tcc_prompt_gen == gen;
    kind = g_tcc_cur.kind;
    tcc_q_unlock();
    if (!active) return;
    /* A queued duplicate of an already answered permission. */
    c = tcc_prompt_stored_choice(kind);
    if (c != TCC_CHOICE_UNKNOWN) {
        tcc_prompt_finish(gen, c, 0);
        return;
    }
    pool = tcc_p_pool_push ? tcc_p_pool_push() : NULL;
    rc = tcc_prompt_present(kind, gen);
    if (pool && tcc_p_pool_pop) tcc_p_pool_pop(pool);
    if (rc > 0) return;
    if (rc == 0 && tcc_p_dispatch_after_f && tcc_p_dispatch_time &&
        g_tcc_prompt_retries < TCC_PROMPT_RETRY_MAX) {
        g_tcc_prompt_retries++;
        tcc_p_dispatch_after_f(tcc_p_dispatch_time(0, (int64_t)TCC_PROMPT_RETRY_MS * 1000000LL),
                               tcc_main_q, ctx,
                               (void (*)(void *))tcc_sign_fn((void *)tcc_prompt_attempt_cb));
        return;
    }
    tcc_log("[tcc] no window can present the permission alert; headless reply\n");
    tcc_prompt_finish(gen, TCC_CHOICE_FALLBACK, 0);
}

static void tcc_prompt_pump_cb(void *unused) {
    uint64_t gen;
    (void)unused;
    __atomic_store_n(&g_tcc_pump_queued, 0, __ATOMIC_RELEASE);
    tcc_q_lock();
    if (g_tcc_prompt_active || g_tcc_q_len == 0) {
        tcc_q_unlock();
        return;
    }
    g_tcc_cur = g_tcc_q[g_tcc_q_head];
    g_tcc_q_head = (g_tcc_q_head + 1u) % TCC_PROMPT_QUEUE_CAP;
    g_tcc_q_len--;
    g_tcc_prompt_active = 1;
    gen = ++g_tcc_prompt_gen;
    g_tcc_prompt_retries = 0;
    tcc_q_unlock();
    tcc_prompt_attempt_cb((void *)(uintptr_t)gen);
}

int tcc_prompt_user_async(int kind, tcc_prompt_done_fn done, void *ctx) {
    int ok = 0;
    if (kind < 0 || kind >= TCC_PROMPT_KIND_COUNT || !done) return -1;
    if (!tcc_prompt_dialogs_enabled()) return -1;
    tcc_q_lock();
    if (g_tcc_q_len < TCC_PROMPT_QUEUE_CAP) {
        unsigned slot = (g_tcc_q_head + g_tcc_q_len) % TCC_PROMPT_QUEUE_CAP;
        g_tcc_q[slot].kind = kind;
        g_tcc_q[slot].done = done;
        g_tcc_q[slot].ctx = ctx;
        g_tcc_q_len++;
        ok = 1;
    }
    tcc_q_unlock();
    if (!ok) {
        tcc_log("[tcc] permission prompt queue full; headless reply\n");
        return -1;
    }
    tcc_prompt_schedule_pump();
    return 0;
}

/* ---- block-completion hooks routed through the prompt ---- */

static void tcc_prompt_block_done(void *ctx, int choice) {
    tcc_ctx *c = (tcc_ctx *)ctx;
    c->granted = choice == TCC_CHOICE_ALLOW || choice == TCC_CHOICE_ONCE;
    tcc_p_dispatch_async_f(tcc_main_q, c, (void (*)(void *))tcc_sign_fn((void *)tcc_deliver_cb));
}

/* Returns 1 when the reply is handled by the prompt path (stored decision
 * or queued alert), 0 to keep the headless reply. */
static int tcc_prompt_for_block(int prompt_kind, int reply_kind, void *block,
                                const char *domain, int64_t code) {
    int stored;
    tcc_ctx *c;
    if (!block || !tcc_prompt_dialogs_enabled()) return 0;
    stored = tcc_prompt_stored_choice(prompt_kind);
    if (stored != TCC_CHOICE_UNKNOWN) {
        tcc_defer_g(reply_kind, block, NULL, domain, code, 0, stored != TCC_CHOICE_DENY);
        return 1;
    }
    c = tcc_ctx_alloc();
    if (!c) return 0;
    c->kind = reply_kind;
    c->block = tcc_p_Block_copy(block);
    c->target = NULL;
    c->domain = domain;
    c->code = code;
    c->granted = 0;
    if (tcc_prompt_user_async(prompt_kind, tcc_prompt_block_done, c) != 0) {
        tcc_p_Block_release(c->block);
        tcc_ctx_free(c);
        return 0;
    }
    return 1;
}

/* ------------------------------------------------------------------ */
/* Hook implementations                                                */
/* ------------------------------------------------------------------ */

static uint8_t tcc_hook_no(void *self, void *sel) {
    (void)self; (void)sel;
    return 0;
}

static int64_t tcc_hook_zero(void *self, void *sel) {
    (void)self; (void)sel;
    return 0;
}

/* AVMediaTypeAudio is @"soun"; everything else is treated as video. */
static int tcc_av_kind(void *media_type) {
    const char *s = media_type ? (const char *)tcc_msg_id(media_type, "UTF8String") : NULL;
    return tcc_streq(s, "soun") ? TCC_PROMPT_MICROPHONE : TCC_PROMPT_CAMERA;
}

static int64_t tcc_hook_av_status(void *self, void *sel, void *type) {
    (void)self; (void)sel;
    if (!tcc_prompt_dialogs_enabled()) return TCC_STATUS_DENIED;
    return tcc_tri(tcc_av_kind(type), 0, TCC_STATUS_DENIED, 3 /* Authorized */);
}

static int64_t tcc_hook_cn_status(void *self, void *sel, void *entity) {
    (void)self; (void)sel; (void)entity;
    return tcc_tri(TCC_PROMPT_CONTACTS, 0, TCC_STATUS_DENIED, 3 /* Authorized */);
}

static int tcc_ek_kind(int64_t entity) {
    return entity == 1 ? TCC_PROMPT_REMINDERS : TCC_PROMPT_CALENDAR;
}

static int64_t tcc_hook_ek_status(void *self, void *sel, void *entity) {
    (void)self; (void)sel;
    return tcc_tri(tcc_ek_kind((int64_t)(intptr_t)entity), 0, TCC_STATUS_DENIED, 3 /* FullAccess */);
}

static int64_t tcc_hook_un_status(void *self, void *sel) {
    (void)self; (void)sel;
    return tcc_un_status_now();
}

static uint64_t tcc_hook_record_permission(void *self, void *sel) {
    (void)self; (void)sel;
    return (uint64_t)tcc_tri(TCC_PROMPT_MICROPHONE, 0x756e6474 /* 'undt' */,
                             TCC_RECORD_PERMISSION_DENY, 0x67726e74 /* 'grnt' */);
}

/* DeviceCheck / App Attest */
static void tcc_hook_dc_error1(void *self, void *sel, void *block) {
    (void)self; (void)sel;
    tcc_defer(TCC_K_NIL_ERR, block, NULL, TCC_DC_ERROR_DOMAIN, TCC_DC_ERROR_UNSUPPORTED, 0);
}

static void tcc_hook_dc_error3(void *self, void *sel, void *key, void *hash, void *block) {
    (void)self; (void)sel; (void)key; (void)hash;
    tcc_defer(TCC_K_NIL_ERR, block, NULL, TCC_DC_ERROR_DOMAIN, TCC_DC_ERROR_UNSUPPORTED, 0);
}

/* UserNotifications */
static void tcc_hook_un_request(void *self, void *sel, uint64_t options, void *block) {
    (void)self; (void)sel; (void)options;
    if (tcc_prompt_for_block(TCC_PROMPT_NOTIFICATIONS, TCC_K_BOOL_NIL, block, NULL, 0)) return;
    tcc_defer(TCC_K_BOOL_NIL, block, NULL, NULL, 0, 0);
}

static void tcc_hook_un_settings(void *self, void *sel, void *block) {
    (void)self; (void)sel;
    tcc_defer(TCC_K_SETTINGS, block, NULL, NULL, 0, 0);
}

static void tcc_hook_un_add(void *self, void *sel, void *request, void *block) {
    (void)self; (void)sel; (void)request;
    tcc_defer(TCC_K_NIL, block, NULL, NULL, 0, 0);
}

static void tcc_hook_un_list(void *self, void *sel, void *block) {
    (void)self; (void)sel;
    tcc_defer(TCC_K_EMPTY_ARRAY, block, NULL, NULL, 0, 0);
}

static void tcc_hook_apns_register(void *self, void *sel) {
    (void)sel;
    if (!self) return;
    tcc_defer(TCC_K_APNS_FAIL, NULL, self, TCC_APNS_ERROR_DOMAIN, TCC_APNS_ERROR_CODE, 1);
}

/* AVFoundation / AVFAudio */
static void tcc_hook_bool_block_arg1(void *self, void *sel, void *block) {
    (void)self; (void)sel;
    if (tcc_prompt_for_block(TCC_PROMPT_MICROPHONE, TCC_K_BOOL, block, NULL, 0)) return;
    tcc_defer(TCC_K_BOOL, block, NULL, NULL, 0, 0);
}

static void tcc_hook_av_request(void *self, void *sel, void *media_type, void *block) {
    (void)self; (void)sel;
    if (block && tcc_prompt_dialogs_enabled() &&
        tcc_prompt_for_block(tcc_av_kind(media_type), TCC_K_BOOL, block, NULL, 0))
        return;
    tcc_defer(TCC_K_BOOL, block, NULL, NULL, 0, 0);
}

/* LocalAuthentication: DeviceOwnerAuthentication (2) needs a passcode,
 * biometric policies need biometry; neither exists here. */
static int64_t tcc_la_code(int64_t policy) {
    return policy == 2 ? TCC_LA_ERROR_PASSCODE_NOT_SET : TCC_LA_ERROR_BIOMETRY_NA;
}

static uint8_t tcc_hook_la_can_evaluate(void *self, void *sel, int64_t policy, void **error) {
    (void)self; (void)sel;
    if (error) *error = tcc_error(TCC_LA_ERROR_DOMAIN, tcc_la_code(policy));
    return 0;
}

/* Face ID consent is asked once for biometric policies; the reply stays
 * an honest "biometry not available" error either way. */
static void tcc_hook_la_evaluate(void *self, void *sel, int64_t policy, void *reason, void *block) {
    (void)self; (void)sel; (void)reason;
    if (policy != 2 && tcc_prompt_for_block(TCC_PROMPT_FACEID, TCC_K_BOOL_ERR, block,
                                            TCC_LA_ERROR_DOMAIN, tcc_la_code(policy)))
        return;
    tcc_defer(TCC_K_BOOL_ERR, block, NULL, TCC_LA_ERROR_DOMAIN, tcc_la_code(policy), 0);
}

/* Contacts / EventKit */
static void tcc_hook_cn_request(void *self, void *sel, int64_t entity, void *block) {
    (void)self; (void)sel; (void)entity;
    if (tcc_prompt_for_block(TCC_PROMPT_CONTACTS, TCC_K_BOOL_NIL, block, NULL, 0)) return;
    tcc_defer(TCC_K_BOOL_NIL, block, NULL, NULL, 0, 0);
}

static void tcc_hook_ek_request(void *self, void *sel, int64_t entity, void *block) {
    (void)self; (void)sel;
    if (tcc_prompt_for_block(tcc_ek_kind(entity), TCC_K_BOOL_NIL, block, NULL, 0)) return;
    tcc_defer(TCC_K_BOOL_NIL, block, NULL, NULL, 0, 0);
}

static void tcc_hook_ek_events(void *self, void *sel, void *block) {
    (void)self; (void)sel;
    if (tcc_prompt_for_block(TCC_PROMPT_CALENDAR, TCC_K_BOOL_NIL, block, NULL, 0)) return;
    tcc_defer(TCC_K_BOOL_NIL, block, NULL, NULL, 0, 0);
}

static void tcc_hook_ek_reminders(void *self, void *sel, void *block) {
    (void)self; (void)sel;
    if (tcc_prompt_for_block(TCC_PROMPT_REMINDERS, TCC_K_BOOL_NIL, block, NULL, 0)) return;
    tcc_defer(TCC_K_BOOL_NIL, block, NULL, NULL, 0, 0);
}

/* ------------------------------------------------------------------ */
/* Installation                                                        */
/* ------------------------------------------------------------------ */

static int tcc_ensure_syms(void) {
    if (g_tcc_syms_resolved) return 0;
    tcc_p_objc_getClass = (void *(*)(const char *))tcc_sign_fn(tcc_dlsym("objc_getClass"));
    tcc_p_sel_registerName = (void *(*)(const char *))tcc_sign_fn(tcc_dlsym("sel_registerName"));
    tcc_p_class_getClassMethod = (void *(*)(void *, void *))tcc_sign_fn(tcc_dlsym("class_getClassMethod"));
    tcc_p_class_getInstanceMethod = (void *(*)(void *, void *))tcc_sign_fn(tcc_dlsym("class_getInstanceMethod"));
    tcc_p_method_setImplementation = (void *(*)(void *, void *))tcc_sign_fn(tcc_dlsym("method_setImplementation"));
    tcc_p_objc_msgSend = tcc_sign_fn(tcc_dlsym("objc_msgSend"));
    tcc_p_dispatch_async_f = (void (*)(void *, void *, void (*)(void *)))
        tcc_sign_fn(tcc_dlsym("dispatch_async_f"));
    tcc_main_q = tcc_dlsym("_dispatch_main_q");
    tcc_p_Block_copy = (void *(*)(const void *))tcc_sign_fn(tcc_dlsym("_Block_copy"));
    tcc_p_Block_release = (void (*)(const void *))tcc_sign_fn(tcc_dlsym("_Block_release"));
    if (!tcc_p_objc_getClass || !tcc_p_sel_registerName || !tcc_p_class_getClassMethod ||
        !tcc_p_class_getInstanceMethod || !tcc_p_method_setImplementation || !tcc_p_objc_msgSend ||
        !tcc_p_dispatch_async_f || !tcc_main_q || !tcc_p_Block_copy || !tcc_p_Block_release) {
        return -1;
    }
    {
        void *(*get_global)(long, unsigned long) = (void *(*)(long, unsigned long))
            tcc_sign_fn(tcc_dlsym("dispatch_get_global_queue"));
        tcc_global_q = get_global ? get_global(0, 0) : NULL;
        if (!tcc_global_q) tcc_global_q = tcc_main_q;
    }
    tcc_p_pool_push = (void *(*)(void))tcc_sign_fn(tcc_dlsym("objc_autoreleasePoolPush"));
    tcc_p_pool_pop = (void (*)(void *))tcc_sign_fn(tcc_dlsym("objc_autoreleasePoolPop"));
    tcc_p_malloc = (void *(*)(size_t))tcc_sign_fn(tcc_dlsym("malloc"));
    tcc_p_free = (void (*)(void *))tcc_sign_fn(tcc_dlsym("free"));
    if (!tcc_p_free) tcc_p_malloc = NULL;
    tcc_p_objc_addLoadImageFunc = (void (*)(void (*)(const void *)))
        tcc_sign_fn(tcc_dlsym("objc_addLoadImageFunc"));
    tcc_p_dispatch_after_f = (void (*)(uint64_t, void *, void *, void (*)(void *)))
        tcc_sign_fn(tcc_dlsym("dispatch_after_f"));
    tcc_p_dispatch_time = (uint64_t (*)(uint64_t, int64_t))tcc_sign_fn(tcc_dlsym("dispatch_time"));
    tcc_stack_block_isa = tcc_dlsym("_NSConcreteStackBlock");
    g_tcc_syms_resolved = 1;
    return 0;
}

static void tcc_swizzle(uint64_t bit, const char *cls_name, int class_method,
                        const char *sel_name, void *imp) {
    void *cls;
    void *sel;
    void *m;
    if (g_tcc_hooks & bit) return;
    cls = tcc_p_objc_getClass(cls_name);
    if (!cls) return;
    sel = tcc_p_sel_registerName(sel_name);
    if (!sel) return;
    m = class_method ? tcc_p_class_getClassMethod(cls, sel) : tcc_p_class_getInstanceMethod(cls, sel);
    if (!m) return;
    (void)tcc_p_method_setImplementation(m, tcc_sign_fn(imp));
    g_tcc_hooks |= bit;
    __atomic_store_n(&g_tcc_hooks_pub, g_tcc_hooks, __ATOMIC_RELEASE);
}

static void tcc_install_all(void) {
    /* DeviceCheck */
    tcc_swizzle(TCC_HOOK_DC_SUPPORTED, "DCDevice", 0, "isSupported", (void *)tcc_hook_no);
    tcc_swizzle(TCC_HOOK_DC_TOKEN, "DCDevice", 0, "generateTokenWithCompletionHandler:",
                (void *)tcc_hook_dc_error1);
    tcc_swizzle(TCC_HOOK_AA_SUPPORTED, "DCAppAttestService", 0, "isSupported", (void *)tcc_hook_no);
    tcc_swizzle(TCC_HOOK_AA_GENKEY, "DCAppAttestService", 0, "generateKeyWithCompletionHandler:",
                (void *)tcc_hook_dc_error1);
    tcc_swizzle(TCC_HOOK_AA_ATTEST, "DCAppAttestService", 0,
                "attestKey:clientDataHash:completionHandler:", (void *)tcc_hook_dc_error3);
    tcc_swizzle(TCC_HOOK_AA_ASSERT, "DCAppAttestService", 0,
                "generateAssertion:clientDataHash:completionHandler:", (void *)tcc_hook_dc_error3);
    /* UserNotifications */
    tcc_swizzle(TCC_HOOK_UN_REQUEST, "UNUserNotificationCenter", 0,
                "requestAuthorizationWithOptions:completionHandler:", (void *)tcc_hook_un_request);
    tcc_swizzle(TCC_HOOK_UN_SETTINGS, "UNUserNotificationCenter", 0,
                "getNotificationSettingsWithCompletionHandler:", (void *)tcc_hook_un_settings);
    tcc_swizzle(TCC_HOOK_UN_SETTINGS_STATUS, "UNNotificationSettings", 0, "authorizationStatus",
                (void *)tcc_hook_un_status);
    tcc_swizzle(TCC_HOOK_UN_ADD, "UNUserNotificationCenter", 0,
                "addNotificationRequest:withCompletionHandler:", (void *)tcc_hook_un_add);
    tcc_swizzle(TCC_HOOK_UN_PENDING, "UNUserNotificationCenter", 0,
                "getPendingNotificationRequestsWithCompletionHandler:", (void *)tcc_hook_un_list);
    tcc_swizzle(TCC_HOOK_UN_DELIVERED, "UNUserNotificationCenter", 0,
                "getDeliveredNotificationsWithCompletionHandler:", (void *)tcc_hook_un_list);
    tcc_swizzle(TCC_HOOK_APNS_REGISTER, "UIApplication", 0, "registerForRemoteNotifications",
                (void *)tcc_hook_apns_register);
    /* AVFoundation / AVFAudio */
    tcc_swizzle(TCC_HOOK_AV_STATUS, "AVCaptureDevice", 1, "authorizationStatusForMediaType:",
                (void *)tcc_hook_av_status);
    tcc_swizzle(TCC_HOOK_AV_REQUEST, "AVCaptureDevice", 1, "requestAccessForMediaType:completionHandler:",
                (void *)tcc_hook_av_request);
    tcc_swizzle(TCC_HOOK_AS_RECORD_PERM, "AVAudioSession", 0, "recordPermission",
                (void *)tcc_hook_record_permission);
    tcc_swizzle(TCC_HOOK_AS_RECORD_REQ, "AVAudioSession", 0, "requestRecordPermission:",
                (void *)tcc_hook_bool_block_arg1);
    tcc_swizzle(TCC_HOOK_AA_RECORD_PERM, "AVAudioApplication", 0, "recordPermission",
                (void *)tcc_hook_record_permission);
    tcc_swizzle(TCC_HOOK_AA_RECORD_REQ, "AVAudioApplication", 1,
                "requestRecordPermissionWithCompletionHandler:", (void *)tcc_hook_bool_block_arg1);
    /* LocalAuthentication */
    tcc_swizzle(TCC_HOOK_LA_CAN_EVAL, "LAContext", 0, "canEvaluatePolicy:error:",
                (void *)tcc_hook_la_can_evaluate);
    tcc_swizzle(TCC_HOOK_LA_EVAL, "LAContext", 0, "evaluatePolicy:localizedReason:reply:",
                (void *)tcc_hook_la_evaluate);
    tcc_swizzle(TCC_HOOK_LA_BIOMETRY, "LAContext", 0, "biometryType", (void *)tcc_hook_zero);
    /* Contacts */
    tcc_swizzle(TCC_HOOK_CN_STATUS, "CNContactStore", 1, "authorizationStatusForEntityType:",
                (void *)tcc_hook_cn_status);
    tcc_swizzle(TCC_HOOK_CN_REQUEST, "CNContactStore", 0, "requestAccessForEntityType:completionHandler:",
                (void *)tcc_hook_cn_request);
    /* EventKit */
    tcc_swizzle(TCC_HOOK_EK_STATUS, "EKEventStore", 1, "authorizationStatusForEntityType:",
                (void *)tcc_hook_ek_status);
    tcc_swizzle(TCC_HOOK_EK_REQUEST, "EKEventStore", 0, "requestAccessToEntityType:completion:",
                (void *)tcc_hook_ek_request);
    tcc_swizzle(TCC_HOOK_EK_FULL_EVENTS, "EKEventStore", 0, "requestFullAccessToEventsWithCompletion:",
                (void *)tcc_hook_ek_events);
    tcc_swizzle(TCC_HOOK_EK_WRITE_EVENTS, "EKEventStore", 0, "requestWriteOnlyAccessToEventsWithCompletion:",
                (void *)tcc_hook_ek_events);
    tcc_swizzle(TCC_HOOK_EK_FULL_REMINDERS, "EKEventStore", 0, "requestFullAccessToRemindersWithCompletion:",
                (void *)tcc_hook_ek_reminders);
    /* StoreKit 1 */
    tcc_swizzle(TCC_HOOK_SK_CAN_PAY, "SKPaymentQueue", 1, "canMakePayments", (void *)tcc_hook_no);
}

/* Runs under libobjc's runtime lock: only reads the Mach-O header. */
static int tcc_mh_is_target(const void *mh) {
    const uint8_t *base = (const uint8_t *)mh;
    uint32_t magic, ncmds, sizeofcmds, off, limit;
    if (!base || (((uintptr_t)base) & 3u) != 0) return 0;
    magic = *(const uint32_t *)base;
    if (magic != 0xfeedfacfu) return 0;
    ncmds = *(const uint32_t *)(base + 16);
    sizeofcmds = *(const uint32_t *)(base + 20);
    if (ncmds == 0 || ncmds > 512u || sizeofcmds < 8u || sizeofcmds > 131072u) return 0;
    off = 32u;
    limit = 32u + sizeofcmds;
    for (uint32_t i = 0; i < ncmds; i++) {
        uint32_t cmd, cmdsize;
        if (off + 8u > limit) break;
        cmd = *(const uint32_t *)(base + off);
        cmdsize = *(const uint32_t *)(base + off + 4);
        if (cmdsize < 8u || (cmdsize & 3u) != 0 || cmdsize > limit - off) break;
        if (cmd == 0x0du /* LC_ID_DYLIB */ && cmdsize >= 24u) {
            uint32_t name_off = *(const uint32_t *)(base + off + 8);
            const char *name;
            size_t n = 0, max;
            if (name_off < 24u || name_off >= cmdsize) return 0;
            name = (const char *)(base + off + name_off);
            max = (size_t)(cmdsize - name_off);
            while (n < max && name[n]) n++;
            return tcc_ends_with(name, n, "/DeviceCheck") ||
                   tcc_ends_with(name, n, "/UserNotifications") ||
                   tcc_ends_with(name, n, "/UIKitCore") ||
                   tcc_ends_with(name, n, "/AVFoundation") ||
                   tcc_ends_with(name, n, "/AVFAudio") ||
                   tcc_ends_with(name, n, "/LocalAuthentication") ||
                   tcc_ends_with(name, n, "/Contacts") ||
                   tcc_ends_with(name, n, "/EventKit") ||
                   tcc_ends_with(name, n, "/StoreKit");
        }
        off += cmdsize;
    }
    return 0;
}

static void tcc_async_reinstall_cb(void *ctx) {
    (void)ctx;
    __atomic_store_n(&g_tcc_reinstall_queued, 0, __ATOMIC_RELEASE);
    (void)tcc_hooks_install();
}

static void tcc_on_load_image(const void *mh) {
    if (__atomic_load_n(&g_tcc_in_register, __ATOMIC_ACQUIRE)) return;
    if (__atomic_load_n(&g_tcc_hooks_pub, __ATOMIC_ACQUIRE) == TCC_HOOK_ALL) return;
    if (!tcc_mh_is_target(mh)) return;
    if (__atomic_exchange_n(&g_tcc_reinstall_queued, 1, __ATOMIC_ACQ_REL) == 0) {
        tcc_p_dispatch_async_f(tcc_main_q, NULL,
                               (void (*)(void *))tcc_sign_fn((void *)tcc_async_reinstall_cb));
    }
}

int tcc_hooks_install(void) {
    const char *off = tcc_getenv("IOSWINE_NO_TCC_HOOKS");
    uint64_t before, after;
    void (*add_load)(void (*)(const void *)) = NULL;

    if (off && off[0] == '1' && off[1] == '\0') {
        tcc_log("[tcc] hooks disabled by IOSWINE_NO_TCC_HOOKS=1\n");
        return -1;
    }
    if (__atomic_load_n(&g_tcc_hooks_pub, __ATOMIC_ACQUIRE) == TCC_HOOK_ALL) return 0;
    if (__atomic_exchange_n(&g_tcc_installing, 1, __ATOMIC_ACQ_REL) != 0) {
        return __atomic_load_n(&g_tcc_hooks_pub, __ATOMIC_ACQUIRE) ? 0 : -1;
    }
    if (tcc_ensure_syms() != 0) {
        __atomic_store_n(&g_tcc_installing, 0, __ATOMIC_RELEASE);
        return -1;
    }
    before = g_tcc_hooks;
    tcc_install_all();
    after = g_tcc_hooks;
    if (after != TCC_HOOK_ALL && !g_tcc_watcher_registered && tcc_p_objc_addLoadImageFunc) {
        g_tcc_watcher_registered = 1;
        add_load = tcc_p_objc_addLoadImageFunc;
    }
    __atomic_store_n(&g_tcc_installing, 0, __ATOMIC_RELEASE);

    if ((after & ~before) & (TCC_HOOK_DC_TOKEN | TCC_HOOK_AA_GENKEY)) tcc_log("[tcc] DeviceCheck hooks installed\n");
    if ((after & ~before) & TCC_HOOK_UN_REQUEST) tcc_log("[tcc] UserNotifications hooks installed\n");
    if ((after & ~before) & TCC_HOOK_AV_STATUS) tcc_log("[tcc] AVCaptureDevice hooks installed\n");
    if ((after & ~before) & TCC_HOOK_LA_EVAL) tcc_log("[tcc] LocalAuthentication hooks installed\n");
    if ((after & ~before) & TCC_HOOK_CN_STATUS) tcc_log("[tcc] Contacts hooks installed\n");
    if ((after & ~before) & TCC_HOOK_EK_STATUS) tcc_log("[tcc] EventKit hooks installed\n");
    if ((after & ~before) & TCC_HOOK_SK_CAN_PAY) tcc_log("[tcc] StoreKit hooks installed\n");

    if (add_load) {
        __atomic_store_n(&g_tcc_in_register, 1, __ATOMIC_RELEASE);
        add_load((void (*)(const void *))tcc_sign_fn((void *)tcc_on_load_image));
        __atomic_store_n(&g_tcc_in_register, 0, __ATOMIC_RELEASE);
    }
    return after ? 0 : -1;
}

uint64_t tcc_hooks_installed_mask(void) {
    return __atomic_load_n(&g_tcc_hooks_pub, __ATOMIC_ACQUIRE);
}

#ifdef TCC_HOST_TEST
void tcc_hooks_test_configure(const tcc_ops_t *ops) {
    g_tcc_ops = ops;
    g_tcc_syms_resolved = 0;
    g_tcc_hooks = 0;
    __atomic_store_n(&g_tcc_hooks_pub, 0, __ATOMIC_RELEASE);
    g_tcc_watcher_registered = 0;
    g_tcc_in_register = 0;
    g_tcc_reinstall_queued = 0;
    g_tcc_installing = 0;
    tcc_p_malloc = NULL;
    tcc_p_free = NULL;
    for (unsigned i = 0; i < TCC_POOL_SLOTS; i++) g_tcc_pool_used[i] = 0;
    g_tcc_ctx_live = 0;
    tcc_p_dispatch_after_f = NULL;
    tcc_p_dispatch_time = NULL;
    tcc_stack_block_isa = NULL;
    g_tcc_q_head = g_tcc_q_len = 0;
    g_tcc_q_lock = 0;
    g_tcc_prompt_active = 0;
    g_tcc_prompt_retries = 0;
    g_tcc_pump_queued = 0;
    g_tcc_choices_loaded = 0;
}

void tcc_hooks_test_simulate_image_load(const void *mh) {
    tcc_on_load_image(mh);
}

unsigned tcc_hooks_test_ctx_in_use(void) {
    return __atomic_load_n(&g_tcc_ctx_live, __ATOMIC_ACQUIRE);
}
#endif
