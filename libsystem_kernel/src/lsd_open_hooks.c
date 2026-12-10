/* lsd_open_hooks.c: -[UIApplication canOpenURL:] without lsd.
 *
 * 23G90 path: UIKitCore sends -[LSApplicationWorkspace
 * isApplicationAvailableToOpenURL:includePrivateURLSchemes:error:], which
 * calls isApplicationAvailableToOpenURLCommon:includePrivateURLSchemes:error:
 * (CoreServices 0x1816f57f8). A process that cannot map the LaunchServices
 * database asks com.apple.lsd.open (_LSDOpenProtocol canOpenURL:...) over
 * NSXPC. ioswine serves neither, so every probe did a failing bootstrap
 * look-up and came back with NSCocoaErrorDomain 4099 "Couldn't communicate
 * with a helper application"; YouTube probed 300+ schemes per run.
 *
 * The hook answers locally, as iOS does for this device: YES for a scheme
 * the app itself declares in CFBundleURLTypes (lsd.c), otherwise NO with
 * NSOSStatusErrorDomain -10814 (kLSApplicationNotFoundErr), the error real
 * iOS returns for an app that is not installed. No other app is installed
 * and URLs cannot be handed to another iOS app.
 *
 * Installed from __libkernel_init_late and retried from the ipc.c send
 * loop until CoreServices' class is realized. IOSWINE_NO_CANOPENURL_HOOK=1
 * leaves the stock method in place. No em dashes are used in this file. */
#include "lsd.h"

#if defined(__aarch64__) && !defined(__linux__)
#include "linux.h"

extern const char *lsk_getenv(const char *name);

#define LO_GAPIS_ADDR     0x1ec954040ULL
#define LO_GAPIS_OBJ_DISC 0x63faULL
#define LO_SLOT_DLSYM     16ULL
#define LO_DIV_DLSYM      0x839dULL
#define LO_LS_APP_NOT_FOUND (-10814)

static void *(*lo_objc_getClass)(const char *);
static void *(*lo_sel_registerName)(const char *);
static void *(*lo_class_getInstanceMethod)(void *, void *);
static void *(*lo_method_setImplementation)(void *, void *);
static void *lo_msgSend;
static void **lo_status_domain; /* &NSOSStatusErrorDomain */
static int g_lo_state;          /* 0 untried, 1 installed, -1 disabled */
static unsigned g_lo_calls;

static void *lo_sign_fn(void *p) {
    if (!p) return 0;
    uint64_t v = (uint64_t)p;
    __asm__ volatile("xpaci %0\n" "paciza %0\n" : "+r"(v));
    return (void *)v;
}

static __attribute__((noinline)) void *lo_dlsym(const char *name) {
    uint64_t obj = *(volatile uint64_t *)LO_GAPIS_ADDR;
    uint64_t vt, obj_div, slot_addr, fn, fn_div;
    if (!obj) return 0;
    vt = *(volatile uint64_t *)obj;
    obj_div = (obj & 0x0000ffffffffffffULL) | (LO_GAPIS_OBJ_DISC << 48);
    __asm__ volatile("autda %0, %1" : "+r"(vt) : "r"(obj_div));
    slot_addr = vt + LO_SLOT_DLSYM * 8ULL;
    fn = *(volatile uint64_t *)slot_addr;
    fn_div = (slot_addr & 0x0000ffffffffffffULL) | (LO_DIV_DLSYM << 48);

    register uint64_t x0 __asm__("x0") = obj;
    register uint64_t x1 __asm__("x1") = (uint64_t)(intptr_t)-2; /* RTLD_DEFAULT */
    register uint64_t x2 __asm__("x2") = (uint64_t)name;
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
          "cc", "memory");
    return (void *)x0;
}

static void *lo_send0(void *obj, const char *sel) {
    if (!obj) return 0;
    return ((void *(*)(void *, void *))lo_msgSend)(obj, lo_sel_registerName(sel));
}

/* Autoreleased NSError(NSOSStatusErrorDomain, -10814). */
static void *lo_not_found_error(void) {
    void *domain = lo_status_domain ? *lo_status_domain : 0;
    if (!domain) {
        void *str = lo_objc_getClass("NSString");
        domain = str ? ((void *(*)(void *, void *, const char *))lo_msgSend)(
                           str, lo_sel_registerName("stringWithUTF8String:"), "NSOSStatusErrorDomain")
                     : 0;
    }
    void *cls = lo_objc_getClass("NSError");
    if (!cls || !domain) return 0;
    return ((void *(*)(void *, void *, void *, long, void *))lo_msgSend)(
        cls, lo_sel_registerName("errorWithDomain:code:userInfo:"), domain, LO_LS_APP_NOT_FOUND, 0);
}

static unsigned char lo_available(void *self, void *cmd, void *url, unsigned char include_private,
                                  void **error) {
    (void)self; (void)cmd; (void)include_private;
    const char *scheme = (const char *)lo_send0(lo_send0(url, "scheme"), "UTF8String");
    if (__atomic_fetch_add(&g_lo_calls, 1, __ATOMIC_RELAXED) == 0) {
        static const char line[] = "[lsd-open] canOpenURL answered locally (own CFBundleURLSchemes only)\n";
        (void)sys_write(2, line, sizeof(line) - 1);
    }
    if (error) *error = 0;
    if (scheme && lsd_main_bundle_handles_url(scheme)) return 1;
    if (error) *error = lo_not_found_error();
    return 0;
}

__attribute__((visibility("hidden"))) int lsd_open_hooks_install(void) {
    if (g_lo_state) return g_lo_state > 0 ? 0 : -1;
    const char *off = lsk_getenv("IOSWINE_NO_CANOPENURL_HOOK");
    if (off && off[0] == '1' && !off[1]) {
        g_lo_state = -1;
        return -1;
    }
    if (!lo_objc_getClass) {
        lo_objc_getClass = (void *(*)(const char *))lo_sign_fn(lo_dlsym("objc_getClass"));
        lo_sel_registerName = (void *(*)(const char *))lo_sign_fn(lo_dlsym("sel_registerName"));
        lo_class_getInstanceMethod = (void *(*)(void *, void *))lo_sign_fn(lo_dlsym("class_getInstanceMethod"));
        lo_method_setImplementation = (void *(*)(void *, void *))lo_sign_fn(lo_dlsym("method_setImplementation"));
        lo_msgSend = lo_sign_fn(lo_dlsym("objc_msgSend"));
        if (!lo_objc_getClass || !lo_sel_registerName || !lo_class_getInstanceMethod ||
            !lo_method_setImplementation || !lo_msgSend) {
            lo_objc_getClass = 0;
            return 1;
        }
    }
    void *cls = lo_objc_getClass("LSApplicationWorkspace");
    if (!cls) return 1; /* CoreServices not realized yet: retried later */
    void *m = lo_class_getInstanceMethod(
        cls, lo_sel_registerName("isApplicationAvailableToOpenURLCommon:includePrivateURLSchemes:error:"));
    if (!m) {
        g_lo_state = -1;
        return -1;
    }
    lo_status_domain = (void **)lo_dlsym("NSOSStatusErrorDomain");
    (void)lo_method_setImplementation(m, lo_sign_fn((void *)lo_available));
    g_lo_state = 1;
    static const char line[] = "[lsd-open] canOpenURL hook installed\n";
    (void)sys_write(2, line, sizeof(line) - 1);
    return 0;
}

#else

__attribute__((visibility("hidden"))) int lsd_open_hooks_install(void) { return -1; }

#endif
