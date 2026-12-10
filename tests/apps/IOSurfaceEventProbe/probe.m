/* The private 23G90 calls behind CAMetalLayer's listener diagnostic. No Metal
 * driver, presenter or helper. The callback must come from IOKit's queue. */
#include <stdint.h>
#include <stddef.h>

__attribute__((objc_root_class)) @interface NSObject
+ (id)alloc;
- (id)init;
- (void)release;
@end
@interface IOSurfaceSharedEvent : NSObject
- (id)initWithMachPort:(uint32_t)port;
- (uint32_t)eventPort;
- (uint64_t)signaledValue;
- (void)setSignaledValue:(uint64_t)value;
- (_Bool)waitUntilSignaledValue:(uint64_t)value timeoutMS:(uint32_t)ms;
@end

typedef void (^notification_block)(IOSurfaceSharedEvent *, uint64_t);
extern uint32_t _ioSurfaceConnectInternal(_Bool);
extern void *IONotificationPortCreate(uint32_t mainPort);
extern uint32_t IONotificationPortGetMachPort(void *);
extern void IONotificationPortSetDispatchQueue(void *, void *);
extern void IONotificationPortDestroy(void *);
extern uint32_t IOSurfaceSharedEventAddEventListener(id, void *);
extern uint32_t IOSurfaceSharedEventRemoveEventListener(id);
extern uint32_t IOSurfaceSharedEventNotifyEventListener(id, IOSurfaceSharedEvent *, uint32_t,
                                                       uint64_t, notification_block);
extern void *dispatch_get_global_queue(long, unsigned long);
extern void *dispatch_semaphore_create(long);
extern long dispatch_semaphore_signal(void *), dispatch_semaphore_wait(void *, uint64_t);
extern uint64_t dispatch_time(uint64_t, int64_t);
extern int printf(const char *, ...), fflush(void *);

static void *completed;
static IOSurfaceSharedEvent *received_event;
static uint64_t received_value;
static unsigned deliveries;

static int probe(id listener, uint32_t registration) {
    IOSurfaceSharedEvent *event = [[IOSurfaceSharedEvent alloc] init];
    uint32_t port = [event eventPort];
    printf("surface-event: create port=0x%x\n", port);
    int rc = 12;
    IOSurfaceSharedEvent *alias = NULL;
    if (!port) goto out;
    alias = [[IOSurfaceSharedEvent alloc] initWithMachPort:port];
    if (!alias || [alias signaledValue] || [alias waitUntilSignaledValue:1 timeoutMS:2]) goto out;
    const uint64_t base = UINT64_C(0x100000000);
    [event setSignaledValue:base];
    [alias setSignaledValue:1];
    if ([event signaledValue] != base || ![alias waitUntilSignaledValue:base timeoutMS:2]) goto out;
    printf("surface-event: timeline=ok alias=ok timeout=ok\n");
    if (registration) { rc = 11; goto out; }
    rc = 13;
    completed = dispatch_semaphore_create(0);
    if (!completed) goto out;
    for (unsigned i = 1; i <= 3; ++i) {
        uint64_t target = base + i;
        /* The third registration is made after its threshold has passed. */
        if (i == 3) [alias setSignaledValue:target];
        uint32_t kr = IOSurfaceSharedEventNotifyEventListener(listener, event, port, target,
            ^(IOSurfaceSharedEvent *sender, uint64_t value) {
                received_event = sender;
                received_value = value;
                ++deliveries;
                dispatch_semaphore_signal(completed);
            });
        printf("surface-event: arm=%u kr=0x%08x\n", i, kr);
        fflush(NULL);
        if (kr) goto out;
        if (i != 3) {
            if (!dispatch_semaphore_wait(completed, dispatch_time(0, 2000000))) goto out;
            [alias setSignaledValue:target];
        }
        if (dispatch_semaphore_wait(completed, dispatch_time(0, 3000000000)) ||
            deliveries != i || received_event != event || received_value != target) goto out;
    }
    if (!dispatch_semaphore_wait(completed, dispatch_time(0, 2000000))) goto out;
    printf("surface-event: callbacks=3 same-event=ok once=ok already-signaled=ok\n");
    rc = 0;
out:
    [alias release];
    [event release];
    return rc;
}

int main(void) {
    uint32_t conn = _ioSurfaceConnectInternal(0);
    void *notify = IONotificationPortCreate(0);
    uint32_t wake = notify ? IONotificationPortGetMachPort(notify) : 0;
    printf("surface-event: connection=0x%x wake=0x%x\n", conn, wake);
    if (!conn || !wake) {
        if (notify) IONotificationPortDestroy(notify);
        return 10;
    }
    id listener = [[NSObject alloc] init];
    IONotificationPortSetDispatchQueue(notify, dispatch_get_global_queue(0, 0));
    uint32_t add = IOSurfaceSharedEventAddEventListener(listener, notify);
    printf("surface-event: add=0x%08x\n", add);
    fflush(NULL);
    int rc = probe(listener, add);
    if (!add) {
        uint32_t remove = IOSurfaceSharedEventRemoveEventListener(listener);
        printf("surface-event: remove=0x%08x\n", remove);
        if (remove && !rc) rc = 14;
    }
    IONotificationPortSetDispatchQueue(notify, NULL);
    IONotificationPortDestroy(notify);
    [listener release];
    printf("surface-event: exit=%d\n", rc);
    return rc;
}
