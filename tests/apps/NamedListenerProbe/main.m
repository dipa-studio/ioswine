/* SDK-free declarations for the Foundation APIs exercised by this fixture. */
#import "../NetProbe/FixtureAPI.h"

@interface NSObject (ProbeAllocation)
+ (instancetype)alloc;
@end
@interface NSDate : NSObject
+ (instancetype)dateWithTimeIntervalSinceNow:(double)seconds;
@end
@interface NSRunLoop : NSObject
+ (instancetype)currentRunLoop;
- (void)runUntilDate:(NSDate *)date;
@end
@class NSXPCConnection, NSXPCListener;
@protocol NSXPCListenerDelegate
- (_Bool)listener:(NSXPCListener *)listener shouldAcceptNewConnection:(NSXPCConnection *)connection;
@end
@interface NSXPCInterface : NSObject
+ (instancetype)interfaceWithProtocol:(Protocol *)protocol;
@end
@interface NSXPCListener : NSObject
- (instancetype)initWithMachServiceName:(NSString *)name;
- (void)setDelegate:(id<NSXPCListenerDelegate>)delegate;
- (void)resume;
@end
@interface NSXPCConnection : NSObject
- (instancetype)initWithMachServiceName:(NSString *)name options:(unsigned long)options;
- (void)setRemoteObjectInterface:(NSXPCInterface *)interface;
- (void)setExportedInterface:(NSXPCInterface *)interface;
- (void)setExportedObject:(id)object;
- (id)remoteObjectProxyWithErrorHandler:(void (^)(NSError *))handler;
- (void)resume;
@end

@protocol NamedListenerEcho
- (void)echoNonce:(unsigned long long)nonce reply:(void (^)(unsigned long long))reply;
@end

uint64_t mach_absolute_time(void);
struct timebase { uint32_t numer, denom; };
int mach_timebase_info(struct timebase *info);
#define LOG(fmt, ...) do { printf("NamedListenerProbe: " fmt "\n", ##__VA_ARGS__); fflush(NULL); } while (0)

static NSString *const service = @"org.ioswine.test.named-listener";
static NSXPCListener *listener;
static NSXPCInterface *interface;
static NSXPCConnection *client, *server;
static id<NSXPCListenerDelegate> delegate;
static unsigned long long nonce;
static int accepted, handled, outcome = -1;
static uint64_t timeoutTicks;

static void finish(int code) {
    int pending = -1;
    if (mach_absolute_time() - nonce >= timeoutTicks) code = 12;
    __atomic_compare_exchange_n(&outcome, &pending, code, 0, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
}

@interface EchoDelegate : NSObject <NSXPCListenerDelegate, NamedListenerEcho> @end
@implementation EchoDelegate
- (_Bool)listener:(NSXPCListener *)sender shouldAcceptNewConnection:(NSXPCConnection *)connection {
    LOG("listener:shouldAcceptNewConnection:");
    if (sender != listener || !connection || __atomic_exchange_n(&accepted, 1, __ATOMIC_ACQ_REL)) {
        finish(13);
        return 0;
    }
    server = connection;
    [connection setExportedInterface:interface];
    [connection setExportedObject:self];
    [connection resume];
    return 1;
}
- (void)echoNonce:(unsigned long long)value reply:(void (^)(unsigned long long))reply {
    LOG("server received nonce=%llu", value);
    if (value != nonce || !reply || __atomic_exchange_n(&handled, 1, __ATOMIC_ACQ_REL)) {
        finish(14);
        return;
    }
    reply(value);
}
@end

int main(void) {
    @autoreleasepool {
        LOG("start service=%s", [service UTF8String]);
        struct timebase tb;
        if (mach_timebase_info(&tb) || !tb.numer || !tb.denom) { LOG("FAIL timebase"); return 11; }
        nonce = mach_absolute_time();
        timeoutTicks = (uint64_t)(20.0 * NSEC_PER_SEC * tb.denom / tb.numer);
        interface = [NSXPCInterface interfaceWithProtocol:@protocol(NamedListenerEcho)];
        delegate = [EchoDelegate new];
        listener = [[NSXPCListener alloc] initWithMachServiceName:service];
        client = [[NSXPCConnection alloc] initWithMachServiceName:service options:0];
        if (!interface || !delegate || !listener || !client) {
            LOG("FAIL Foundation setup");
            return 11;
        }
        [listener setDelegate:delegate];
        LOG("listener resume");
        [listener resume];
        [client setRemoteObjectInterface:interface];
        LOG("client resume");
        [client resume];
        id<NamedListenerEcho> proxy = [client remoteObjectProxyWithErrorHandler:^(NSError *error) {
            LOG("proxy error domain=%s code=%ld", [[error domain] UTF8String], [error code]);
            finish(15);
        }];
        if (!proxy) { LOG("FAIL no remote proxy"); return 11; }
        LOG("client sends nonce=%llu", nonce);
        [proxy echoNonce:nonce reply:^(unsigned long long value) {
            LOG("client reply nonce=%llu", value);
            int ok = value == nonce && __atomic_load_n(&accepted, __ATOMIC_ACQUIRE) &&
                     __atomic_load_n(&handled, __ATOMIC_ACQUIRE);
            finish(ok ? 0 : 16);
        }];
        /* Keep the original main thread alive to service Foundation and return
         * one authoritative status to the loader. An outer timeout covers a
         * synchronous call that does not return. */
        NSRunLoop *loop = [NSRunLoop currentRunLoop];
        if (!loop) { LOG("FAIL no main run loop"); return 11; }
        int code;
        while ((code = __atomic_load_n(&outcome, __ATOMIC_ACQUIRE)) == -1) {
            if (mach_absolute_time() - nonce >= timeoutTicks) {
                finish(12);
                continue;
            }
            @autoreleasepool { [loop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.05]]; }
        }
        LOG("%s code=%d accepted=%d handled=%d", code == 0 ? "PASS" : "FAIL", code,
            __atomic_load_n(&accepted, __ATOMIC_ACQUIRE), __atomic_load_n(&handled, __ATOMIC_ACQUIRE));
        return code;
    }
}
