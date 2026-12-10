/* Minimal public Objective-C declarations for the pinned arm64 guest. */
@interface NSError : NSObject
- (long)code;
@end
@interface DCDevice : NSObject
+ (instancetype)currentDevice;
- (BOOL)isSupported;
- (void)generateTokenWithCompletionHandler:(void (^)(NSData *, NSError *))handler;
@end
@interface DCAppAttestService : NSObject
+ (instancetype)sharedService;
- (BOOL)isSupported;
- (void)generateKeyWithCompletionHandler:(void (^)(NSString *, NSError *))handler;
@end
@interface UNNotificationSettings : NSObject
- (long)authorizationStatus;
@end
@interface UNUserNotificationCenter : NSObject
+ (instancetype)currentNotificationCenter;
- (void)requestAuthorizationWithOptions:(NSUInteger)options completionHandler:(void (^)(BOOL, NSError *))handler;
- (void)getNotificationSettingsWithCompletionHandler:(void (^)(UNNotificationSettings *))handler;
@end
extern NSString *const AVMediaTypeVideo;
@interface AVCaptureDevice : NSObject
+ (long)authorizationStatusForMediaType:(NSString *)type;
+ (void)requestAccessForMediaType:(NSString *)type completionHandler:(void (^)(BOOL))handler;
@end
@interface LAContext : NSObject
- (BOOL)canEvaluatePolicy:(long)policy error:(NSError **)error;
- (void)evaluatePolicy:(long)policy localizedReason:(NSString *)reason reply:(void (^)(BOOL, NSError *))reply;
@end
@interface CNContactStore : NSObject
+ (long)authorizationStatusForEntityType:(long)entity;
- (void)requestAccessForEntityType:(long)entity completionHandler:(void (^)(BOOL, NSError *))handler;
@end
@interface SKPaymentQueue : NSObject
+ (BOOL)canMakePayments;
@end
@interface CLLocationManager : NSObject
- (void)setDelegate:(id)delegate;
- (void)requestWhenInUseAuthorization;
@end
@interface ATTrackingManager : NSObject
+ (void)requestTrackingAuthorizationWithCompletionHandler:(void (^)(NSUInteger))handler;
@end
@interface PHPhotoLibrary : NSObject
+ (long)authorizationStatusForAccessLevel:(long)level;
+ (void)requestAuthorizationForAccessLevel:(long)level handler:(void (^)(long))handler;
@end
