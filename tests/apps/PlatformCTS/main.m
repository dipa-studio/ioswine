#import "API.h"

static int passed, failed, skipped;
static const char *only;
static bool selected(const char *name) { return !only || !strcmp(only, name); }
static void begin(const char *name) { printf("CTS_BEGIN name=%s\n", name); fflush(0); }
#define CHECK(name, ok, fmt, ...) do { \
    bool success = (ok); if (success) ++passed; else ++failed; \
    printf("CTS_CHECK name=%s status=%s detail=" fmt "\n", name, success ? "PASS" : "FAIL", ##__VA_ARGS__); \
    fflush(0); \
} while (0)
static void finish(void) {
    printf("CTS_SUMMARY pass=%d fail=%d skip=%d\n", passed, failed, skipped);
    fflush(0);
    exit(failed != 0);
}
static bool enabled(const char *name) { const char *v = getenv(name); return v && !strcmp(v, "1"); }
static uint64_t uptime_ns(void) { return clock_gettime_nsec_np(8 /* CLOCK_UPTIME_RAW */); }

#include "Darwin.inc"
#include "Permissions.inc"

#define PROBE(f) {#f, f}
static bool needsUI(void) {
    return selected("cadisplaylink_ticks") || selected("scrollview_overscroll_bounce");
}

static void uname_ios(void) {
    struct utsname u = {0};
    int rc = uname(&u);
    u.sysname[255] = u.machine[255] = 0;
    CHECK(__func__, rc == 0 && !strcmp(u.sysname, "Darwin") && !strcmp(u.machine, "iPhone17,3"),
          "rc=%d sysname=%s machine=%s", rc, u.sysname, u.machine);
}
static void dyld_sdk(void) {
    // The linker supplies this symbol for the main image, even without dyld SPI.
    extern const uint32_t _mh_execute_header[];
    const uint32_t *cmd = _mh_execute_header + 8;
    size_t left = _mh_execute_header[5];
    unsigned linked = 0;
    for (unsigned i = 0; i < _mh_execute_header[4] && left >= 8; i++) {
        unsigned size = cmd[1];
        if (size < 8 || size > left || size % 4) break;
        if (cmd[0] == 0x32 && size >= 24 && cmd[2] == 2) { linked = cmd[4]; break; }
        left -= size; cmd += size / 4;
    }
    unsigned sdk = dyld_get_program_sdk_version();
    bool v17 = dyld_program_sdk_at_least((dyld_build_version_t){2, 17u << 16});
    bool v26 = dyld_program_sdk_at_least((dyld_build_version_t){2, 26u << 16});
    CHECK(__func__, linked == (17u << 16) && sdk == linked && v17 && !v26,
          "linked=0x%x sdk=0x%x ge17=%d ge26=%d", linked, sdk, v17, v26);
}

struct worker { int calls, syncs; };
static void *churn(void *arg) {
    struct worker *w = arg;
    dispatch_queue_t q = dispatch_queue_create("org.ioswine.cts.churn", 0);
    if (!q) return 0;
    for (int i = 0; i < 200; i++) {
        unsigned port = mach_thread_self();
        if (!port || mach_port_deallocate(mach_task_self_, port)) break;
        w->calls++;
        dispatch_sync(q, ^{ w->syncs++; });
    }
    dispatch_release(q);
    return 0;
}
static void thread_self_churn(void) {
    pthread_t threads[4];
    static struct worker workers[4];
    int started = 0, joined = 0, calls = 0, syncs = 0;
    while (started < 4 && !pthread_create(&threads[started], 0, churn, &workers[started])) ++started;
    for (int i = 0; i < started; i++) {
        if (pthread_join(threads[i], 0)) continue;
        ++joined; calls += workers[i].calls; syncs += workers[i].syncs;
    }
    CHECK(__func__, joined == 4 && calls == 800 && syncs == 800,
          "workers=%d rights=%d syncs=%d", joined, calls, syncs);
}
static void thread_info_self(void) {
    int basic[10] = {0}; // struct thread_basic_info: two time_values and six integers
    uint64_t ids[3] = {0}; // thread_id, thread_handle, dispatch_qaddr
    unsigned bc = 10, ic = 6, port = mach_thread_self();
    int br = thread_info(port, 3, basic, &bc), ir = thread_info(port, 4, (int *)ids, &ic);
    int dr = mach_port_deallocate(mach_task_self_, port);
    CHECK(__func__, port && !br && !ir && !dr && bc == 10 && ic == 6 && ids[0],
          "basic=%d/%u identifier=%d/%u nonzero_tid=%d dealloc=%d", br, bc, ir, ic, ids[0] != 0, dr);
}
static void kevent_pipe(void) {
    enum { ReadFilter = -1, Add = 1, Eof = 0x8000, Error = 0x4000 };
    int fds[2] = {-1,-1}, kq = kqueue();
    struct timespec timeout = {0, 50000000};
    int reg = -1, ready = -1, empty = -1, eof = -1;
    bool readEvent = false, eofEvent = false;
    uint64_t waitNs = 0;
    if (kq >= 0 && pipe(fds) == 0) {
        struct kevent change = {.ident=(uintptr_t)fds[0], .filter=ReadFilter, .flags=Add}, event = {0};
        reg = kevent(kq, &change, 1, 0, 0, &timeout);
        if (!reg && write(fds[1], "X", 1) == 1) {
            ready = kevent(kq, 0, 0, &event, 1, &timeout);
            readEvent = ready == 1 && event.ident == change.ident && event.filter == ReadFilter &&
                        !(event.flags & (Error | Eof)) && event.data >= 1;
            char byte = 0;
            if (read(fds[0], &byte, 1) == 1 && byte == 'X') {
                uint64_t start = uptime_ns();
                empty = kevent(kq, 0, 0, &event, 1, &timeout);
                uint64_t end = uptime_ns();
                if (end > start) waitNs = end - start;
            }
            close(fds[1]); fds[1] = -1;
            event = (struct kevent){0};
            eof = kevent(kq, 0, 0, &event, 1, &timeout);
            eofEvent = eof == 1 && event.ident == change.ident && event.filter == ReadFilter &&
                       (event.flags & Eof) && !(event.flags & Error);
        }
        close(fds[0]); if (fds[1] >= 0) close(fds[1]);
    }
    if (kq >= 0) close(kq);
    CHECK(__func__, !reg && readEvent && !empty && waitNs >= 45000000 && eofEvent,
          "register=%d ready=%d/read:%d drained=%d wait_ms=%llu closed=%d/eof:%d", reg, ready, readEvent,
          empty, (unsigned long long)(waitNs / 1000000), eof, eofEvent);
}
static void notify_register(void) {
    int t1 = -1, t2 = -1;
    unsigned check = notify_register_check("com.apple.system.network_information", &t1);
    unsigned dispatch = notify_register_dispatch("com.apple.mobile.keybagd.lock_status", &t2, &_dispatch_main_q, ^(int token){ (void)token; });
    if (!check) notify_cancel(t1);
    if (!dispatch) notify_cancel(t2);
    CHECK(__func__, !check && !dispatch, "check=%u dispatch=%u", check, dispatch);
}
static void keychain_access_group(void) {
    NSString *service = @"org.ioswine.fixture.platformcts", *account = [NSUUID UUID].UUIDString;
    NSData *bytes = [NSData dataWithBytes:"\0CTS\xff" length:5];
    id yes = (__bridge id)kCFBooleanTrue;
    NSDictionary *add = @{kSecClass:kSecClassGenericPassword, kSecAttrService:service, kSecAttrAccount:account,
        kSecValueData:bytes, kSecReturnAttributes:yes};
    NSDictionary *key = @{kSecClass:kSecClassGenericPassword, kSecAttrService:service, kSecAttrAccount:account};
    const void *value = 0, *attributes = 0;
    int a = SecItemAdd(add, &attributes), r = -1, d = -1;
    id attrs = (__bridge_transfer id)attributes;
    id group = [attrs isKindOfClass:[NSDictionary class]] ? [attrs objectForKey:kSecAttrAccessGroup] : nil;
    // Unsigned ioswine fixtures have no provisioning profile. Only the private
    // runner supplies the synthetic group in that single-container scenario.
    const char *fixtureGroup = getenv("CTS_DEFAULT_GROUP");
    if (!group && fixtureGroup) group = [NSString stringWithUTF8String:fixtureGroup];
    if (!a) {
        if ([group isKindOfClass:[NSString class]]) {
            NSDictionary *read = @{kSecClass:kSecClassGenericPassword, kSecAttrService:service, kSecAttrAccount:account,
                                   kSecAttrAccessGroup:group, kSecReturnData:yes};
            r = SecItemCopyMatching(read, &value);
        }
        d = SecItemDelete(key);
    }
    id result = (__bridge_transfer id)value;
    bool exact = [bytes isEqual:result];
    CHECK(__func__, !a && !r && exact && !d, "add=%d copy=%d bytes_equal=%d delete=%d", a, r, exact, d);
}
static void uttype_bundle_and_dyn(void) {
    UTType *data = UTTypeData;
    UTType *custom = [UTType typeWithFilenameExtension:@"ctsfoo" conformingToType:data];
    UTType *unknown = [UTType typeWithFilenameExtension:@"zzunknown99" conformingToType:data];
    UTType *json = [UTType typeWithFilenameExtension:@"json" conformingToType:data];
    bool declared = [custom.identifier isEqual:@"org.ioswine.fixture.ctsfoo"] && [custom conformsToType:data];
    bool dynamic = [unknown.identifier hasPrefix:@"dyn."] && [unknown conformsToType:data];
    bool builtin = [json.identifier isEqual:@"public.json"];
    CHECK(__func__, declared && dynamic && builtin, "declared=%d dyn_conforms=%d json=%d", declared, dynamic, builtin);
}
static void audiosession_latency(void) {
    AVAudioSession *session = [AVAudioSession sharedInstance];
    double latency = session.outputLatency, rate = session.sampleRate;
    CHECK(__func__, latency > 0 && rate >= 44100, "output_seconds=%.6f sample_hz=%.0f", latency, rate);
}
static void necp_nw_path(void) {
    static const char *types[] = {"other", "wifi", "cellular", "wired", "loopback"};
    nw_path_monitor_t monitor = nw_path_monitor_create();
    dispatch_queue_t q = dispatch_queue_create("org.ioswine.cts.path", 0);
    dispatch_semaphore_t signal = dispatch_semaphore_create(0);
    __block nw_path_t first = nil;
    int status = 0, iface = -1;
    if (monitor && q && signal) {
        nw_path_monitor_set_queue(monitor, q);
        nw_path_monitor_set_update_handler(monitor, ^(nw_path_t path){
            if (!first) { first = path; dispatch_semaphore_signal(signal); }
        });
        nw_path_monitor_start(monitor);
        if (!dispatch_semaphore_wait(signal, dispatch_time(0, 1000000000))) {
            status = nw_path_get_status(first);
            const int preference[] = {1, 2, 3, 4, 0}; // prefer named interfaces over 'other'
            for (unsigned i = 0; i < sizeof(preference)/sizeof(preference[0]); i++) {
                if (nw_path_uses_interface_type(first, preference[i])) { iface = preference[i]; break; }
            }
        }
        nw_path_monitor_cancel(monitor);
    }
    if (q) dispatch_release(q);
    struct ipv4_address target = {.length=sizeof(target), .family=2, .address={192,0,2,1}};
    uint32_t flags = 0;
    const void *reach = SCNetworkReachabilityCreateWithAddress(0, &target);
    bool queried = reach && SCNetworkReachabilityGetFlags(reach, &flags);
    if (reach) CFRelease(reach);
    // CTS_LIVE_WIFI: 0 = private empty netns, 1 = device netns and Wi-Fi,
    // 2 = device netns and any real uplink (Wi-Fi, cellular or wired).
    const char *mode = getenv("CTS_LIVE_WIFI");
    int live = mode && !strcmp(mode, "1") ? 1 : mode && !strcmp(mode, "2") ? 2 : 0;
    bool valid = status == 2 || status == 3 || (status == 1 && iface >= 0);
    bool uplink = status == 1 && (live == 1 ? iface == 1 : iface >= 1 && iface <= 3);
    CHECK(__func__, queried && valid && (!live || uplink),
          "status=%d interface=%s live=%d reachability=%d flags=0x%x",
          status, iface < 0 ? "none" : types[iface], live, queried, flags);
}
static void xattr_fd(void) {
    char path[1024], names[1024], value[5];
    const char key[] = "org.ioswine.fixture.platformcts", data[] = "A\0BC";
    const char *dir = getenv("TMPDIR");
    int length = dir ? snprintf(path, sizeof(path), "%s/cts.XXXXXX", dir) : -1;
    int fd = length > 0 && (size_t)length < sizeof(path) ? mkstemp(path) : -1;
    int set = -1, removed = -1, error = 0;
    long got = -1, listed = -1, after = 0;
    bool found = false, exact = false;
    if (fd >= 0) {
        set = fsetxattr(fd, key, data, sizeof(data), 0, 0);
        if (!set) {
            got = fgetxattr(fd, key, value, sizeof(value), 0, 0);
            exact = got == sizeof(data) && !memcmp(data, value, sizeof(data));
            listed = flistxattr(fd, names, sizeof(names), 0);
            for (long i = 0; listed <= (long)sizeof(names) && i + (long)sizeof(key) <= listed; i++) {
                if ((!i || !names[i-1]) && !memcmp(names+i, key, sizeof(key))) found = true;
            }
            removed = fremovexattr(fd, key, 0);
            after = fgetxattr(fd, key, value, sizeof(value), 0, 0);
        }
        error = *__error(); close(fd); unlink(path);
    } else error = *__error();
    CHECK(__func__, !set && exact && found && !removed && after == -1 && error == 93 /* Darwin ENOATTR */,
          "set=%d bytes=%ld listed=%ld found=%d remove=%d post_read=%ld errno=%d", set, got, listed, found, removed, after, error);
}
static void proc_pid_rusage_check(void) {
    struct { uint8_t uuid[16]; uint64_t prefix[6], resident_size, tail[28]; } info = {0};
    _Static_assert(sizeof(info) == 296 && offsetof(typeof(info), resident_size) == 64, "Darwin rusage_info_v4 ABI");
    int rc = proc_pid_rusage(getpid(), 4, &info);
    CHECK("proc_pid_rusage", !rc && info.resident_size, "rc=%d resident_nonzero=%d", rc, info.resident_size != 0);
}
static void metal_device_and_lib(void) {
    if (!enabled("IOSWINE_METAL_PLUGIN")) {
        ++skipped; printf("CTS_CHECK name=metal_device_and_lib status=SKIP detail=plugin-disabled\n"); fflush(0); return;
    }
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    NSBundle *app = [NSBundle mainBundle];
    NSString *path = [app pathForResource:@"Shaders" ofType:@"bundle"];
    NSBundle *fixture = path ? [NSBundle bundleWithPath:path] : nil;
    NSError *missingError = nil, *presentError = nil;
    id missing = app ? [device newDefaultLibraryWithBundle:app error:&missingError] : nil;
    id present = fixture ? [device newDefaultLibraryWithBundle:fixture error:&presentError] : nil;
    CHECK(__func__, device && app && !missing && missingError && present && !presentError,
          "device=%d missing_error=%d fixture=%d library=%d present_error=%d", device != nil,
          !missing && missingError, fixture != nil, present != nil, presentError != nil);
}

static const struct { const char *name; void (*run)(void); } sceneChecks[] = {
    PROBE(necp_nw_path), PROBE(tcc_devicecheck), PROBE(tcc_appattest), PROBE(tcc_notifications),
    PROBE(tcc_avcapture), PROBE(tcc_localauth), PROBE(tcc_contacts), PROBE(tcc_storekit),
    PROBE(tcc_corelocation_repeat), PROBE(tcc_att_async), PROBE(tcc_photos_status_and_async)
};
@interface CTSApp : UIResponder <UIApplicationDelegate> @end
@implementation CTSApp @end
static int uiFinished, mainResumed, tickCount, displayResult;
static const char *uiPhase = "start";
static void phase(const char *name) { __atomic_store_n(&uiPhase, name, __ATOMIC_RELEASE); }
static void after(double seconds, void (^action)(void)) {
    [NSTimer scheduledTimerWithTimeInterval:seconds repeats:NO block:^(NSTimer *timer) { (void)timer; action(); }];
}
@interface CTSScene : UIResponder <UIWindowSceneDelegate> {
    CADisplayLink *link;
    UIScrollView *scroll;
    double start, previous;
    uint64_t deadline;
    int ticks;
    bool ordered, onMain, recovering, sawIntermediate;
}
@property(nonatomic, strong) UIWindow *window;
@end
@implementation CTSScene
- (void)tick:(CADisplayLink *)sender {
    if (recovering) {
        double y = scroll.contentOffset.y;
        sawIntermediate |= y > -119 && y < -1;
    }
    if (uptime_ns() > deadline) return;
    double now = sender.timestamp;
    ordered &= now > previous;
    onMain &= pthread_main_np() != 0;
    previous = now; ++ticks;
    __atomic_store_n(&tickCount, ticks, __ATOMIC_RELAXED);
}
static void *watchdog(void *arg) {
    (void)arg;
    uint64_t until = uptime_ns() + 3000000000ULL, now;
    while ((now = uptime_ns()) < until) {
        /* A signal can shorten a sleep. Base the verdict on elapsed time. */
        usleep((unsigned)((until - now + 999) / 1000));
    }
    if (__atomic_exchange_n(&uiFinished, 1, __ATOMIC_ACQ_REL)) return 0;
    int resumed = __atomic_load_n(&mainResumed, __ATOMIC_RELAXED), seen = __atomic_load_n(&tickCount, __ATOMIC_RELAXED);
    const char *where = __atomic_load_n(&uiPhase, __ATOMIC_ACQUIRE);
    if (selected("cadisplaylink_ticks"))
        CHECK("cadisplaylink_ticks", __atomic_load_n(&displayResult, __ATOMIC_ACQUIRE),
              "timeout=watchdog_3000ms phase=%s main_resumed=%d ticks=%d", where, resumed, seen);
    if (selected("scrollview_overscroll_bounce"))
        CHECK("scrollview_overscroll_bounce", false, "timeout=watchdog_3000ms phase=%s main_resumed=%d ticks=%d", where, resumed, seen);
    finish();
    return 0;
}
- (void)complete:(double)height {
    double end = recovering ? scroll.contentOffset.y : 0;
    [link invalidate];
    if (__atomic_exchange_n(&uiFinished, 1, __ATOMIC_ACQ_REL)) return;
    if (selected("cadisplaylink_ticks"))
        CHECK("cadisplaylink_ticks", ticks >= 3 && ordered && onMain,
          "ticks=%d increasing=%d main=%d window_ms=500", ticks, ordered, onMain);
    if (selected("scrollview_overscroll_bounce"))
        CHECK("scrollview_overscroll_bounce", height > 0 && start == -120 && sawIntermediate && end >= -1 && end <= 1,
          "start_y=%.2f intermediate=%d end_y=%.2f delay_ms=800", start, sawIntermediate, end);
    finish();
}
- (void)startBounce {
    begin("scrollview_overscroll_bounce");
    phase("bounds");
    CGRect bounds = scroll.bounds;
    phase("content_size");
    scroll.contentSize = (CGSize){bounds.size.width, bounds.size.height + 900};
    phase("overscroll");
    scroll.contentOffset = (CGPoint){0,-120}; start = scroll.contentOffset.y; recovering = true;
    phase("set_content_offset_animated");
    [scroll setContentOffset:(CGPoint){0,0} animated:true];
    phase("await_recovery");
    after(0.8, ^{ [self complete:bounds.size.height]; });
}
- (void)startChecks {
    bool display = selected("cadisplaylink_ticks"), bounce = selected("scrollview_overscroll_bounce");
    pthread_t dog;
    pthread_create(&dog, 0, watchdog, 0);
    if (display) begin("cadisplaylink_ticks");
    ordered = onMain = true;
    phase("create_link");
    link = [CADisplayLink displayLinkWithTarget:self selector:@selector(tick:)];
    phase("register_link");
    [link addToRunLoop:[NSRunLoop mainRunLoop] forMode:NSRunLoopCommonModes];
    phase("await_ticks");
    deadline = uptime_ns() + 500000000;
    dispatch_async(&_dispatch_main_q, ^{ __atomic_store_n(&mainResumed, 1, __ATOMIC_RELAXED); });
    after(display ? 0.5 : 0.001, ^{
        __atomic_store_n(&displayResult, self->ticks >= 3 && self->ordered && self->onMain, __ATOMIC_RELEASE);
        if (bounce) [self startBounce]; else [self complete:0];
    });
}
- (void)scene:(UIScene *)scene willConnectToSession:(UISceneSession *)session options:(UISceneConnectionOptions *)options {
    (void)session; (void)options;
    self.window = [[UIWindow alloc] initWithWindowScene:(UIWindowScene *)scene];
    UIViewController *page = [UIViewController new];
    scroll = [[UIScrollView alloc] initWithFrame:self.window.bounds];
    scroll.contentInsetAdjustmentBehavior = 2; // UIScrollViewContentInsetAdjustmentNever
    scroll.bounces = true; scroll.backgroundColor = [UIColor whiteColor];
    page.view = scroll; self.window.rootViewController = page; [self.window makeKeyAndVisible];
    dispatch_after(dispatch_time(0, 100000000), &_dispatch_main_q, ^{
        dispatch_queue_t q = dispatch_queue_create("org.ioswine.cts.callbacks", 0);
        dispatch_async(q, ^{ @autoreleasepool {
            for (size_t i = 0; i < sizeof(sceneChecks)/sizeof(sceneChecks[0]); i++) {
                if (selected(sceneChecks[i].name)) { begin(sceneChecks[i].name); sceneChecks[i].run(); }
            }
            if (!needsUI()) finish();
            dispatch_async(&_dispatch_main_q, ^{ [self startChecks]; });
        } });
        dispatch_release(q);
    });
}
@end

int main(int argc, char **argv) {
    @autoreleasepool {
        static const struct { const char *name; void (*run)(void); } checks[] = {
            PROBE(uname_ios), PROBE(dyld_sdk), PROBE(thread_self_churn), PROBE(thread_info_self),
            PROBE(kevent_pipe), PROBE(notify_register), PROBE(keychain_access_group), PROBE(uttype_bundle_and_dyn),
            PROBE(audiosession_latency), PROBE(xattr_fd), {"proc_pid_rusage", proc_pid_rusage_check},
            PROBE(metal_device_and_lib), PROBE(sigpipe_ignore), PROBE(kevent_timer), PROBE(kevent_vnode),
            PROBE(vm_read_and_fileport), PROBE(kern_proc_pid_starttime)
        };
        if (argc >= 3 && !strcmp(argv[1], "--only")) only = argv[2];
        for (size_t i = 0; i < sizeof(checks)/sizeof(checks[0]); i++) {
            if (selected(checks[i].name)) { begin(checks[i].name); checks[i].run(); }
        }
        bool sceneNeeded = needsUI();
        for (size_t i = 0; i < sizeof(sceneChecks)/sizeof(sceneChecks[0]); i++) sceneNeeded |= selected(sceneChecks[i].name);
        if (!sceneNeeded) {
            if (!passed && !failed && !skipped) return 2;
            finish();
        }
        return UIApplicationMain(argc, argv, nil, @"CTSApp");
    }
}
