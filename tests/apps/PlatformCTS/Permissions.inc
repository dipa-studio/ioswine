#import "Permissions.h"

typedef void (^Reply)(bool matches);
typedef void (^Request)(Reply reply);
enum ReplyResult { Timeout, BeforeReturn, WrongValue, DeferredMatch };

/* A worker waits; UIKit's main thread issues the request and remains free to
 * service main-queue delegate calls. Each attempt owns its own semaphore and
 * block storage, including when a late reply outlives the timeout. */
static enum ReplyResult observe(Request request) {
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    __block int returned = 0, result = Timeout;
    dispatch_sync(&_dispatch_main_q, ^{
        request(^(bool matches) {
            int seen = __atomic_load_n(&returned, __ATOMIC_ACQUIRE);
            int expected = Timeout;
            int observation = !seen ? BeforeReturn : matches ? DeferredMatch : WrongValue;
            if (__atomic_compare_exchange_n(&result, &expected, observation, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED))
                dispatch_semaphore_signal(done);
        });
        __atomic_store_n(&returned, 1, __ATOMIC_RELEASE);
    });
    if (dispatch_semaphore_wait(done, dispatch_time(0, 1000000000))) return Timeout;
    return __atomic_load_n(&result, __ATOMIC_ACQUIRE);
}

static void checkRepeated(const char *name, bool status, Request request) {
    enum ReplyResult first = observe(request), second = observe(request);
    CHECK(name, status && first == DeferredMatch && second == DeferredMatch,
          "status_ok=%d first=%d second=%d expected=%d", status, first, second, DeferredMatch);
}

static void tcc_devicecheck(void) {
    DCDevice *device = [DCDevice currentDevice];
    checkRepeated(__func__, device && !device.isSupported, ^(Reply reply) {
        [device generateTokenWithCompletionHandler:^(NSData *token, NSError *e) { reply(!token && e.code == 1); }];
    });
}
static void tcc_appattest(void) {
    DCAppAttestService *service = [DCAppAttestService sharedService];
    checkRepeated(__func__, service && !service.isSupported, ^(Reply reply) {
        [service generateKeyWithCompletionHandler:^(NSString *key, NSError *e) { reply(!key && e.code == 1); }];
    });
}
static void tcc_notifications(void) {
    UNUserNotificationCenter *center = [UNUserNotificationCenter currentNotificationCenter];
    enum ReplyResult auth[2], settings[2];
    for (int i = 0; i < 2; i++) {
        auth[i] = observe(^(Reply reply) {
            [center requestAuthorizationWithOptions:4 completionHandler:^(BOOL granted, NSError *e) { reply(!granted && !e); }];
        });
        settings[i] = observe(^(Reply reply) {
            [center getNotificationSettingsWithCompletionHandler:^(UNNotificationSettings *s) { reply(s.authorizationStatus == 1); }];
        });
    }
    CHECK(__func__, auth[0] == DeferredMatch && auth[1] == DeferredMatch && settings[0] == DeferredMatch && settings[1] == DeferredMatch,
          "authorization=%d,%d settings=%d,%d expected=%d", auth[0], auth[1], settings[0], settings[1], DeferredMatch);
}
static void tcc_avcapture(void) {
    long status = [AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeVideo];
    checkRepeated(__func__, status == 2, ^(Reply reply) {
        [AVCaptureDevice requestAccessForMediaType:AVMediaTypeVideo completionHandler:^(BOOL granted) { reply(!granted); }];
    });
}
static void tcc_localauth(void) {
    LAContext *context = [LAContext new];
    NSError *error = nil;
    BOOL available = [context canEvaluatePolicy:1 error:&error];
    enum ReplyResult observed = observe(^(Reply reply) {
        [context evaluatePolicy:1 localizedReason:@"cts" reply:^(BOOL granted, NSError *e) { reply(!granted && e.code == -6); }];
    });
    CHECK(__func__, !available && error.code == -6 && observed == DeferredMatch,
          "available=%d code=%ld reply=%d", available, error.code, observed);
}
static void tcc_contacts(void) {
    CNContactStore *store = [CNContactStore new];
    long status = [CNContactStore authorizationStatusForEntityType:0];
    enum ReplyResult observed = observe(^(Reply reply) {
        [store requestAccessForEntityType:0 completionHandler:^(BOOL granted, NSError *e) { reply(!granted && !e); }];
    });
    CHECK(__func__, status == 2 && observed == DeferredMatch, "status=%ld reply=%d", status, observed);
}
static void tcc_storekit(void) {
    BOOL canPay = [SKPaymentQueue canMakePayments];
    CHECK(__func__, !canPay, "can_make_payments=%d", canPay);
}

@interface CTSLocationDelegate : NSObject
@property(copy) Reply handler;
@end
@implementation CTSLocationDelegate
- (void)locationManagerDidChangeAuthorization:(CLLocationManager *)manager {
    Reply handler = self.handler;
    if (handler) handler(manager != nil && pthread_main_np());
}
@end
static void tcc_corelocation_repeat(void) {
    __block CLLocationManager *manager;
    CTSLocationDelegate *delegate = [CTSLocationDelegate new];
    /* setDelegate: itself delivers a notification. Consume it before testing
     * either request, and keep the manager tied to the main run loop. */
    enum ReplyResult initial = observe(^(Reply reply) {
        manager = [CLLocationManager new];
        delegate.handler = reply;
        [manager setDelegate:delegate];
    });
    checkRepeated(__func__, initial == DeferredMatch, ^(Reply reply) {
        delegate.handler = reply;
        [manager requestWhenInUseAuthorization];
    });
    dispatch_sync(&_dispatch_main_q, ^{ [manager setDelegate:nil]; delegate.handler = nil; });
}
static void tcc_att_async(void) {
    checkRepeated(__func__, true, ^(Reply reply) {
        [ATTrackingManager requestTrackingAuthorizationWithCompletionHandler:^(NSUInteger s) { reply(s == 2); }];
    });
}
static void tcc_photos_status_and_async(void) {
    long status = [PHPhotoLibrary authorizationStatusForAccessLevel:2];
    enum ReplyResult observed = observe(^(Reply reply) {
        [PHPhotoLibrary requestAuthorizationForAccessLevel:2 handler:^(long s) { reply(s == status); }];
    });
    CHECK(__func__, observed == DeferredMatch && status >= 0 && status <= 4, "status=%ld reply=%d", status, observed);
}
