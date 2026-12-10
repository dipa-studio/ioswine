#include "relay.h"
#import "UIKitAPI.h"

@interface NSString : NSObject
- (BOOL)isEqualToString:(NSString *)other;
@end
@interface NSNumber : NSObject
+ (NSNumber *)numberWithBool:(BOOL)value;
@end
@interface NSDictionary : NSObject
+ (instancetype)dictionaryWithObjects:(const id [])objects forKeys:(const id [])keys count:(NSUInteger)n;
@end
@interface NSUserDefaults : NSObject
+ (instancetype)standardUserDefaults;
- (void)registerDefaults:(NSDictionary *)defaults;
@end
@interface NSError : NSObject
+ (instancetype)errorWithDomain:(NSString *)domain code:(long)code userInfo:(id)info;
@end

typedef void (^Interrupted)(void);
typedef void (^Completion)(id process, NSError *error);
typedef void (*Factory)(Class, SEL, NSString *, Interrupted, Completion);
typedef struct objc_method *Method;
typedef void (*IMP)(void);
extern Class objc_getClass(const char *);
extern Method class_getClassMethod(Class, SEL);
extern Method class_getInstanceMethod(Class, SEL);
extern Class class_getSuperclass(Class);
extern IMP method_getImplementation(Method);
extern void objc_msgSend(void);
extern IMP method_setImplementation(Method, IMP);
extern SEL sel_registerName(const char *);
struct mach_header;
extern void objc_addLoadImageFunc(void (*)(const struct mach_header *));
extern char *getenv(const char *);
extern int strcmp(const char *, const char *);
extern char *strstr(const char *, const char *);
extern void dispatch_async(void *, void (^)(void));
extern void dispatch_after(uint64_t, void *, void (^)(void));
extern uint64_t dispatch_time(uint64_t, int64_t);
extern char _dispatch_main_q;
extern uint32_t mach_task_self_;
extern int mach_port_deallocate(uint32_t, uint32_t);
extern int mach_port_mod_refs(uint32_t, uint32_t, int, int);
extern void *xpc_endpoint_create_mach_port_4sim(uint32_t);
extern void *xpc_connection_create_from_endpoint(void *);
extern void xpc_release(void *);
extern int printf(const char *, ...), fflush(void *);
extern int snprintf(char *, unsigned long, const char *, ...);

static NSError *launchError(long code) {
    return [NSError errorWithDomain:@"org.ioswine.WebKitHelper" code:code userInfo:nil];
}

@interface IOSWineWebKitProcess : NSObject {
@public
    struct webkit_relay_result child;
    Interrupted interrupted;
}
- (void)watchChild;
- (void)invalidate;
@end

@interface IOSWineCapabilityGrant : NSObject {
@public
    BOOL valid;
}
@end
@implementation IOSWineCapabilityGrant
- (BOOL)isValid { return valid; }
- (BOOL)invalidate { valid = 0; return 1; }
@end

@implementation IOSWineWebKitProcess
- (id)makeLibXPCConnectionError:(NSError **)error {
    @synchronized(self) {
        /* The endpoint constructor takes the send right (+1), and the
         * connection makes a copy. WebKit retains the +0 method result. */
        if (child.port && !mach_port_mod_refs(mach_task_self_, child.port, 0 /* SEND */, 1)) {
            void *endpoint = xpc_endpoint_create_mach_port_4sim(child.port);
            if (endpoint) {
                void *connection = xpc_connection_create_from_endpoint(endpoint);
                xpc_release(endpoint);
                if (connection) return (__bridge_transfer id)connection;
            } else mach_port_deallocate(mach_task_self_, child.port);
        }
        if (error) *error = launchError(2);
        return nil;
    }
}
- (void)invalidate {
    @synchronized(self) {
        interrupted = nil;
        if (child.token) {
            printf("[webkit] invalidate pid=%u\n", child.pid); fflush(0);
            wk_relay(WK_STOP, child.token, 0, &(struct webkit_relay_result){0});
        }
        if (child.port) mach_port_deallocate(mach_task_self_, child.port);
        child = (struct webkit_relay_result){0};
    }
}
- (void)dealloc { [self invalidate]; }
- (void)watchChild {
    Interrupted notify = nil;
    @synchronized(self) {
        if (!child.token) return;
        struct webkit_relay_result state = {0};
        if (!wk_relay(WK_POLL, child.token, 0, &state) && !state.pid) {
            if (state.token == child.token) {
                printf("[webkit] reaped pid=%u wait status=0x%x\n", child.pid, (unsigned)state.wait_status); fflush(0);
            }
            child.token = 0; /* POLL already retired this child. */
            notify = interrupted;
            [self invalidate];
        } else {
            __weak IOSWineWebKitProcess *weakSelf = self;
            dispatch_after(dispatch_time(0, 250000000), &_dispatch_main_q, ^{ [weakSelf watchChild]; });
        }
    }
    if (notify) notify();
}
/* There is no RunningBoard or UIKit remote visibility interaction for a
 * Linux helper: it is never suspended, so every capability (foreground,
 * background, media) is trivially held. WebKit's ProcessAssertion only
 * checks that a grant exists (23G90 ExtensionCapabilityGrant::isValid,
 * 0x19ec4d400). Returning an error invalidated every assertion: the
 * ProcessThrottler then kept sending WebProcess_PrepareToSuspend, which
 * froze the layer tree after the first commit and never answered
 * DispatchAfterEnsuringDrawing, so the web content stayed detached. */
- (id)grantCapability:(id)cap error:(NSError **)error {
    (void)cap;
    IOSWineCapabilityGrant *grant = [IOSWineCapabilityGrant new];
    if (!grant) { if (error) *error = launchError(3); return nil; }
    grant->valid = 1;
    if (error) *error = nil;
    return grant;
}
- (id)grantCapability:(id)cap error:(NSError **)error invalidationHandler:(Interrupted)handler {
    (void)handler; return [self grantCapability:cap error:error];
}
- (id)createVisibilityPropagationInteraction { return nil; }
@end

static Class contentClass;
static Factory contentFactory, networkFactory, renderingFactory;

/* WebKit preferences that route work to a GPU process. We never spawn one:
 * WebContent paints DOM and canvas itself into IOSurface tiles. The
 * NSUserDefaults keys below are read only for a WKPreferences with an
 * identifier (23G90 WebPreferences::platformGetBoolUserValueForKey checks it
 * first, 0x19f0a9c84); WKWebView's are anonymous, so canvas, media and WebGL
 * stayed GPU-process features in real apps (hCaptcha, YouTube consent). */
static const char *const gpuFeatures[] = {
    "UseGPUProcessForCanvasRenderingEnabled", "UseGPUProcessForDOMRenderingEnabled",
    "UseGPUProcessForMediaEnabled", "UseGPUProcessForWebGLEnabled", "UseGPUProcessForDisplayCapture",
    "CaptureAudioInGPUProcessEnabled", "CaptureVideoInGPUProcessEnabled", "WebGPUEnabled",
};
enum { GPU_FEATURES = sizeof(gpuFeatures) / sizeof(*gpuFeatures), GPU_SLOTS = 32 };
/* Every listed key plus any other feature whose key mentions GPUProcess. */
static id gpuFeatureObjects[GPU_SLOTS];
static SEL gpuFeatureSetters[GPU_SLOTS];
static unsigned gpuFeatureCount;
#define MSG(type, ...) ((type)objc_msgSend)(__VA_ARGS__)

static int responds(id object, const char *selector) {
    return object && MSG(BOOL (*)(id, SEL, SEL), object, sel_registerName("respondsToSelector:"), sel_registerName(selector));
}

/* +_features lists the experimental and internal features; older builds keep
 * internal ones in +_internalDebugFeatures with their own setter. One line
 * names every key turned off and every listed key that was not found. */
static void findGPUFeatures(Class prefs) {
    static int looked;
    if (looked) return;
    looked = 1;
    static const char *const lists[2][2] = {
        { "_features", "_setEnabled:forFeature:" },
        { "_internalDebugFeatures", "_setEnabled:forInternalDebugFeature:" },
    };
    static char changed[1024], missing[256]; /* static: no bzero in this freestanding image */
    unsigned used = 0, listed = 0, gone = 0;
    for (unsigned l = 0; l < 2; ++l) {
        if (!responds((id)prefs, lists[l][0])) continue;
        id features = MSG(id (*)(Class, SEL), prefs, sel_registerName(lists[l][0]));
        if (!responds(features, "count")) continue;
        NSUInteger n = MSG(NSUInteger (*)(id, SEL), features, sel_registerName("count"));
        for (NSUInteger i = 0; i < n && gpuFeatureCount < GPU_SLOTS; ++i) {
            id feature = MSG(id (*)(id, SEL, NSUInteger), features, sel_registerName("objectAtIndex:"), i);
            if (!responds(feature, "key")) continue;
            id key = MSG(id (*)(id, SEL), feature, sel_registerName("key"));
            const char *name = responds(key, "UTF8String") ? MSG(const char *(*)(id, SEL), key, sel_registerName("UTF8String")) : 0;
            if (!name) continue;
            int wanted = strstr(name, "GPUProcess") != 0;
            for (unsigned k = 0; k < GPU_FEATURES; ++k)
                if (!strcmp(name, gpuFeatures[k])) { wanted = 1; listed |= 1u << k; }
            int seen = 0;
            for (unsigned k = 0; k < gpuFeatureCount; ++k) seen |= gpuFeatureObjects[k] == feature;
            if (!wanted || seen) continue;
            gpuFeatureObjects[gpuFeatureCount] = feature;
            gpuFeatureSetters[gpuFeatureCount++] = sel_registerName(lists[l][1]);
            if (used < sizeof(changed) - 1)
                used += (unsigned)snprintf(changed + used, sizeof(changed) - used, " %s", name);
        }
    }
    for (unsigned k = 0, m = 0; k < GPU_FEATURES; ++k)
        if (!(listed & (1u << k)) && m < sizeof(missing) - 1) {
            m += (unsigned)snprintf(missing + m, sizeof(missing) - m, " %s", gpuFeatures[k]);
            ++gone;
        }
    printf("[webkit] GPU-process preferences off (%u):%s%s%s\n", gpuFeatureCount, changed,
           gone ? " | not found:" : "", missing); fflush(0);
}

static void disableGPUFeatures(id prefs) {
    findGPUFeatures(objc_getClass("WKPreferences"));
    for (unsigned k = 0; k < gpuFeatureCount; ++k)
        if (MSG(BOOL (*)(id, SEL, SEL), prefs, sel_registerName("respondsToSelector:"), gpuFeatureSetters[k]))
            MSG(void (*)(id, SEL, BOOL, id), prefs, gpuFeatureSetters[k], NO, gpuFeatureObjects[k]);
}

/* WKWebViewConfiguration's preferences come from API::PageConfiguration
 * (constructInWrapper, no -[WKPreferences init]), so patch them where every
 * code-created WKWebView passes: the designated initializer, before WebKit
 * copies the configuration. */
typedef struct { double x, y, width, height; } BridgeRect;
typedef void *(*WebViewInit)(void *, SEL, BridgeRect, void *);
static WebViewInit webViewInit;
static void *webViewInitHook(void *self, SEL cmd, BridgeRect frame, void *configuration) {
    id config = (__bridge id)configuration;
    if (responds(config, "preferences")) disableGPUFeatures(MSG(id (*)(id, SEL), config, sel_registerName("preferences")));
    return webViewInit(self, cmd, frame, configuration);
}

static int preferencesHooked;
static void installPreferencesHook(void) {
    Class view = objc_getClass("WKWebView");
    SEL sel = sel_registerName("initWithFrame:configuration:");
    Method init = view ? class_getInstanceMethod(view, sel) : 0;
    if (!init || preferencesHooked) return;
    /* Only WKWebView's own implementation, never an inherited UIView one. */
    Method inherited = class_getInstanceMethod(class_getSuperclass(view), sel);
    if (inherited && method_getImplementation(inherited) == method_getImplementation(init)) return;
    preferencesHooked = 1;
    webViewInit = (WebViewInit)method_setImplementation(init, (IMP)webViewInitHook);
}

/* Visible evidence if WebKit still asks for a GPU process; the request goes
 * on to BrowserEngineKit as before. */
static void renderingRequested(Class cls, SEL sel, NSString *bundle, Interrupted onDeath, Completion done) {
    printf("[webkit] GPU process requested (never spawned)\n"); fflush(0);
    renderingFactory(cls, sel, bundle, onDeath, done);
}
static void factory(Class cls, SEL sel, NSString *bundle, Interrupted onDeath, Completion done) {
    BOOL content = cls == contentClass;
    if (![bundle isEqualToString:(content ? @"com.apple.WebKit.WebContent" : @"com.apple.WebKit.Networking")]) {
        (content ? contentFactory : networkFactory)(cls, sel, bundle, onDeath, done);
        return;
    }
    /* PDEATHSIG is tied to the thread that forks. Always use the persistent
     * main thread rather than a transient Swift concurrency/dispatch worker. */
    dispatch_async(&_dispatch_main_q, ^{
        IOSWineWebKitProcess *process = [IOSWineWebKitProcess new];
        if (!process || wk_relay(content ? WK_START_CONTENT : WK_START_NETWORK, 0, 0, &process->child)) {
            done(nil, launchError(1)); return;
        }
        process->interrupted = onDeath;
        printf("[webkit] spawned %s pid=%u\n", content ? "WebContent" : "Networking", process->child.pid); fflush(0);
        done(process, nil);
        [process watchChild]; /* Never call the interruption handler before completion. */
    });
}

static int installFactories(void) {
    if (contentFactory) return 1;
    Class contentCls = objc_getClass("BEWebContentProcess");
    Class networkClass = objc_getClass("BENetworkingProcess");
    Method c = class_getClassMethod(contentCls, sel_registerName("webContentProcessWithBundleID:interruptionHandler:completion:"));
    Method n = class_getClassMethod(networkClass, sel_registerName("networkProcessWithBundleID:interruptionHandler:completion:"));
    if (!c || !n) return 0;
    contentClass = contentCls;
    contentFactory = (Factory)method_setImplementation(c, (IMP)factory);
    networkFactory = (Factory)method_setImplementation(n, (IMP)factory);
    Method r = class_getClassMethod(objc_getClass("BERenderingProcess"),
                                    sel_registerName("renderingProcessWithBundleID:interruptionHandler:completion:"));
    if (r) renderingFactory = (Factory)method_setImplementation(r, (IMP)renderingRequested);
    installPreferencesHook();
    printf("[webkit] BrowserEngineKit factories installed\n"); fflush(0);
    return 1;
}

/* libobjc calls load-image funcs with its runtime lock held, so the swizzle
 * itself runs from the main queue once BrowserEngineKit has been mapped. */
static volatile int retryPending;
static void imageLoaded(const struct mach_header *mh) {
    (void)mh;
    if ((contentFactory && preferencesHooked) || __atomic_exchange_n(&retryPending, 1, __ATOMIC_ACQ_REL)) return;
    dispatch_async(&_dispatch_main_q, ^{
        __atomic_store_n(&retryPending, 0, __ATOMIC_RELEASE);
        if (installFactories()) installPreferencesHook();
    });
}

/* Called once on the main thread before UIApplicationMain, by the probe or
 * by the loader. BrowserEngineKit may load later, with WebKit. */
int ioswine_start_webkit(void) {
    const char *enable = getenv("IOSWINE_WEBKIT_HELPER"), *bin = getenv("IOSWINE_WEBKIT_HELPER_BIN"), *loader = getenv("IOSWINE_LOADER");
    if (!enable || strcmp(enable, "1") || !bin || *bin != '/' || !loader || *loader != '/') return 0;
    /* Register non-persisted defaults in the registration domain so real apps
     * match WebViewProbe and keep DOM/canvas/media/WebGL rendering out of an
     * unspawned GPUProcess. */
    static int defaultsRegistered;
    if (!defaultsRegistered) {
        defaultsRegistered = 1;
        [[NSUserDefaults standardUserDefaults] registerDefaults:@{
            @"WebKit2GPUProcessForDOMRendering": @NO,
            @"WebKit2GPUProcessForCanvasRendering": @NO,
            @"WebKit2GPUProcessForMedia": @NO,
            @"WebKit2GPUProcessForWebGL": @NO,
            @"WebKitUseGPUProcessForDOMRenderingEnabled": @NO,
            @"WebKitUseGPUProcessForCanvasRenderingEnabled": @NO,
            @"WebKitUseGPUProcessForMediaEnabled": @NO,
            @"WebKitUseGPUProcessForWebGLEnabled": @NO,
        }];
    }
    int ready = installFactories();
    static int registered;
    if ((!ready || !preferencesHooked) && !registered) {
        registered = 1;
        objc_addLoadImageFunc(imageLoaded);
    }
    return ready;
}
