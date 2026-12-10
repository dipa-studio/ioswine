/* Additional public arm64 iOS declarations for the SDK-free build. */
#import "../TapLamp/UIKitAPI.h"

@class UIApplication, NSDictionary, NSError;

@interface NSObject (SceneProbeEquality)
- (BOOL)isEqual:(id)other;
@end

@interface NSString : NSObject
+ (instancetype)stringWithFormat:(NSString *)format, ...;
- (const char *)UTF8String;
- (BOOL)isEqualToString:(NSString *)other;
- (NSString *)stringByAppendingPathComponent:(NSString *)component;
+ (instancetype)stringWithContentsOfFile:(NSString *)path encoding:(NSUInteger)encoding error:(NSError **)error;
- (BOOL)writeToFile:(NSString *)path atomically:(BOOL)atomic encoding:(NSUInteger)encoding error:(NSError **)error;
@end

@interface NSError : NSObject
@property(readonly) NSString *domain;
@property(readonly) long code;
@end

@interface NSDictionary : NSObject
+ (instancetype)dictionaryWithObject:(id)value forKey:(id)key;
- (id)objectForKey:(id)key;
@end

@interface NSProcessInfo : NSObject
+ (instancetype)processInfo;
@property(readonly) int processIdentifier;
@end

@interface NSUserActivity : NSObject
- (instancetype)initWithActivityType:(NSString *)type;
@property(readonly) NSString *activityType;
@property(copy) NSDictionary *userInfo;
@property(getter=isEligibleForHandoff) BOOL eligibleForHandoff;
@end

@interface UISceneSession : NSObject
@property(readonly) NSUserActivity *stateRestorationActivity;
@end

@interface UIScene : UIResponder
@property(readonly) long activationState;
@end

@interface UIWindowScene : UIScene
@end

@interface UIWindow (SceneProbeScene)
@property(readonly) UIWindowScene *windowScene;
@end

extern NSString *NSHomeDirectory(void);
extern NSString *const NSCocoaErrorDomain;
enum { NSUTF8StringEncoding = 4, NSFileReadNoSuchFileError = 260 };

struct __sFILE;
extern int fflush(struct __sFILE *);
extern int printf(const char *, ...) __attribute__((format(printf, 1, 2)));
