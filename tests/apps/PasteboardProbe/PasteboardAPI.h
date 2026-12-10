/* Public arm64 iOS ABI for the SDK-free build. */
#import "../TapLamp/UIKitAPI.h"
#define YES ((BOOL)1)

@interface NSObject (PasteboardProbeSelectors)
+ (BOOL)respondsToSelector:(SEL)selector;
@end
@interface NSString : NSObject
@property(readonly) NSUInteger length;
- (BOOL)isEqualToString:(NSString *)other;
- (NSString *)stringByAppendingString:(NSString *)suffix;
@end
@interface NSUUID : NSObject
+ (instancetype)UUID;
@property(readonly) NSString *UUIDString;
@end
@interface NSDate : NSObject
+ (instancetype)dateWithTimeIntervalSinceNow:(double)seconds;
@property(readonly) double timeIntervalSinceNow;
@end
@interface NSRunLoop : NSObject
+ (instancetype)currentRunLoop;
- (void)runUntilDate:(NSDate *)date;
@end
@class NSNotification, NSOperationQueue;
@interface NSNotificationCenter : NSObject
+ (instancetype)defaultCenter;
- (id)addObserverForName:(NSString *)name object:(id)object queue:(NSOperationQueue *)queue
              usingBlock:(void (^)(NSNotification *))block;
- (void)removeObserver:(id)observer;
@end

extern NSString *const UIPasteboardChangedNotification;
@interface UIPasteboard : NSObject
+ (instancetype)pasteboardWithName:(NSString *)name create:(BOOL)create;
+ (void)removePasteboardWithName:(NSString *)name;
@property(readonly) NSString *name;
@property(readonly) long changeCount;
@property(nonatomic, copy) NSString *string;
@end

int printf(const char *, ...) __attribute__((format(printf, 1, 2)));
struct __sFILE;
int fflush(struct __sFILE *);
char *getenv(const char *);
int strcmp(const char *, const char *);

typedef unsigned int mach_port_t;
extern mach_port_t bootstrap_port, mach_task_self_;
int bootstrap_look_up(mach_port_t, const char *, mach_port_t *);
int mach_port_deallocate(mach_port_t, mach_port_t);
