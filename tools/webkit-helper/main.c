#include "../../guest/webkit/relay.h"

extern int WKXPCServiceMain(int argc, const char **argv);
extern void ExtensionEventHandler(void *peer);
extern char *getenv(const char *);
extern int strcmp(const char *, const char *);
extern void *xpc_connection_create(const char *, void *);
extern void *xpc_endpoint_create(void *);
extern uint32_t xpc_endpoint_copy_listener_port_4sim(void *);
extern void xpc_connection_set_event_handler(void *, void (^)(void *));
extern void xpc_connection_resume(void *), xpc_release(void *);
extern const void *xpc_get_type(void *);
extern char _xpc_type_connection, _dispatch_main_q;
extern uint32_t mach_task_self_;
extern int mach_port_deallocate(uint32_t, uint32_t);
extern int printf(const char *, ...), fflush(void *);
extern void *dlopen(const char *, int), *dlsym(void *, const char *);
extern int open(const char *, int, ...), close(int);

#define WEBKIT_FRAMEWORK "/System/Library/Frameworks/WebKit.framework"
static const char framework[] = WEBKIT_FRAMEWORK;
static const char cf_image[] = "/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation";

static const char *initializer(const char *role) {
    if (!strcmp(role, "WebContent")) return "WebContentServiceInitializer";
    if (!strcmp(role, "Networking")) return "NetworkServiceInitializer";
    return 0;
}

static int failed(const char *role, const char *stage) {
    printf("[webkit] %s helper failed: %s\n", role, stage); fflush(0);
    return 1;
}

/* In 23G90 the stock bootstrap handler calls CFBundleGetFunctionPointerForName
 * even when its lookup of com.apple.WebKit returned NULL. Check the same path
 * before accepting any peers. A real bundle created from the canonical URL
 * registers with CF; keep its +1 for the life of this helper. Never substitute
 * a dlsym result or invoke a service initializer ourselves. */
static int prepare_bundle(const char *role, int keep_for_handler) {
    const char *symbol = initializer(role);
    void *cf = dlopen(cf_image, 4 /* RTLD_LOCAL */);
    if (!cf || !symbol) return failed(role, "bundle probe arguments or CoreFoundation");
    void *(*string)(void *, const char *, unsigned) = dlsym(cf, "CFStringCreateWithCString");
    void *(*url)(void *, const unsigned char *, long, unsigned char) = dlsym(cf, "CFURLCreateFromFileSystemRepresentation");
    void *(*by_id)(const void *) = dlsym(cf, "CFBundleGetBundleWithIdentifier");
    void *(*create)(void *, const void *) = dlsym(cf, "CFBundleCreate");
    void *(*identifier)(const void *) = dlsym(cf, "CFBundleGetIdentifier");
    void *(*copy_executable)(void *) = dlsym(cf, "CFBundleCopyExecutableURL");
    unsigned char (*equal)(const void *, const void *) = dlsym(cf, "CFEqual");
    void *(*function)(void *, const void *) = dlsym(cf, "CFBundleGetFunctionPointerForName");
    void (*release)(const void *) = dlsym(cf, "CFRelease");
    if (!string || !url || !by_id || !create || !identifier || !copy_executable || !equal || !function || !release)
        return failed(role, "CoreFoundation bundle APIs");

    void *key = string(0, "com.apple.WebKit", 0x08000100 /* UTF-8 */);
    void *name = string(0, symbol, 0x08000100);
    void *bundle = key ? by_id(key) : 0;
    int initial = bundle != 0, from_path = 0, matching_id = 0;
    void *created = 0;
    if (!bundle && key) {
        void *directory = url(0, (const unsigned char *)framework, sizeof(framework)-1, 1);
        if (directory) {
            created = create(0, directory);
            release(directory);
        }
        from_path = created != 0;
        void *actual = created ? identifier(created) : 0;
        matching_id = actual && equal(actual, key);
        if (matching_id) bundle = by_id(key); /* This is what WebKit will use. */
    }
    int plist = open(WEBKIT_FRAMEWORK "/Info.plist", 0 /* O_RDONLY */);
    if (plist >= 0) close(plist);
    void *wk = dlopen(WEBKIT_FRAMEWORK "/WebKit", 4);
    int exported = wk && dlsym(wk, symbol);
    void *exe_url = bundle ? copy_executable(bundle) : 0;
    if (bundle && name) {
        printf("[webkit] %s checking CF function %s; executable_url=%d image_export=%d\n",
               role, symbol, exe_url != 0, exported);
        fflush(0);
    }
    int resolved = bundle && name && function(bundle, name);
    printf("[webkit] %s bundle=com.apple.WebKit plist_readable=%d initial=%d by_path=%d path_id_matches=%d registered=%d "
           "executable_url=%d initializer=%s image_export=%d cf_function=%d\n", role, plist >= 0, initial, from_path,
           matching_id, bundle != 0, exe_url != 0, symbol, exported, resolved);
    fflush(0);
    if (created && (!keep_for_handler || !resolved || created != bundle)) release(created);
    if (exe_url) release(exe_url);
    if (key) release(key);
    if (name) release(name);
    return resolved ? 0 : failed(role, "WebKit bundle initializer unavailable");
}

/* A command-line helper has no NSApplication/UIApplication main. Keep the
 * CF main loop alive even before WebKit has installed its first source. */
static void run_main_loop(void) {
    void *cf = dlopen(cf_image, 4);
    if (!cf) return;
    void *(*main_loop)(void) = dlsym(cf, "CFRunLoopGetMain");
    void *(*timer)(void *, double, double, unsigned long, long, void (^)(void *)) = dlsym(cf, "CFRunLoopTimerCreateWithHandler");
    void (*add)(void *, void *, const void *) = dlsym(cf, "CFRunLoopAddTimer");
    void (*run)(void) = dlsym(cf, "CFRunLoopRun");
    const void **mode = dlsym(cf, "kCFRunLoopDefaultMode");
    if (!main_loop || !timer || !add || !run || !mode) return;
    void *keepalive = timer(0, 1.e12, 1.e12, 0, 0, ^(void *unused){ (void)unused; });
    if (!keepalive) return;
    add(main_loop(), keepalive, *mode);
    run();
}

int main(int argc, const char **argv) {
    const char *fd = getenv("IOSWINE_WEBKIT_CHILD_FD");
    if (!fd && argc == 3 && !strcmp(argv[1], "--check-bundle"))
        return initializer(argv[2]) ? prepare_bundle(argv[2], 0) : 2;
    if (!fd) return WKXPCServiceMain(argc, argv);
    if (strcmp(fd, "3") || argc != 2 || !initializer(argv[1])) return 2;
    if (prepare_bundle(argv[1], 1)) return 1;
    void *listener = xpc_connection_create(0, &_dispatch_main_q);
    if (!listener) return failed(argv[1], "create listener");
    xpc_connection_set_event_handler(listener, ^(void *event) {
        if (xpc_get_type(event) == &_xpc_type_connection) {
            printf("[webkit] %s accepted XPC peer\n", argv[1]); fflush(0);
            ExtensionEventHandler(event); /* WebKit installs and resumes its own event handler. */
        }
    });
    xpc_connection_resume(listener);
    void *ep = xpc_endpoint_create(listener);
    if (!ep) return failed(argv[1], "create listener endpoint");
    uint32_t port = xpc_endpoint_copy_listener_port_4sim(ep);
    xpc_release(ep);
    int rc = wk_relay(WK_ATTACH, 0, port, &(struct webkit_relay_result){0});
    mach_port_deallocate(mach_task_self_, port);
    if (rc) return failed(argv[1], "attach inherited relay fd to listener");
    printf("[webkit] %s listener ready\n", argv[1]); fflush(0);
    run_main_loop();
    return failed(argv[1], "CF main loop unavailable or stopped");
}
