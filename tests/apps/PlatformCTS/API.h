/* Darwin arm64 ABI only. Keep host libc and framework headers out of the guest. */
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#import "../TapLamp/UIKitAPI.h"

int printf(const char *, ...) __attribute__((format(printf,1,2)));
int snprintf(char *, size_t, const char *, ...) __attribute__((format(printf,3,4)));
struct __sFILE;
int fflush(struct __sFILE *);
void exit(int) __attribute__((noreturn));
int strcmp(const char *, const char *), memcmp(const void *, const void *, size_t);
char *getenv(const char *);
int *__error(void);
struct utsname { char sysname[256], nodename[256], release[256], version[256], machine[256]; };
int uname(struct utsname *);
typedef struct { uint32_t platform, version; } dyld_build_version_t;
uint32_t dyld_get_program_sdk_version(void);
bool dyld_program_sdk_at_least(dyld_build_version_t);

typedef struct _opaque_pthread_t *pthread_t;
int pthread_create(pthread_t *, const void *, void *(*)(void *), void *);
int pthread_join(pthread_t, void **), pthread_main_np(void);
int usleep(unsigned);
extern unsigned mach_task_self_;
unsigned mach_thread_self(void);
int mach_port_deallocate(unsigned, unsigned), thread_info(unsigned, int, int *, unsigned *);
typedef struct dispatch_queue_s *dispatch_queue_t;
extern struct dispatch_queue_s _dispatch_main_q;
dispatch_queue_t dispatch_queue_create(const char *, void *);
void dispatch_sync(dispatch_queue_t, void (^)(void)), dispatch_release(void *);
void dispatch_after(uint64_t, dispatch_queue_t, void (^)(void));
void dispatch_async(dispatch_queue_t, void (^)(void));
uint64_t dispatch_time(uint64_t, int64_t);
typedef id dispatch_semaphore_t;
dispatch_semaphore_t dispatch_semaphore_create(long) __attribute__((ns_returns_retained));
long dispatch_semaphore_wait(dispatch_semaphore_t, uint64_t), dispatch_semaphore_signal(dispatch_semaphore_t);
uint32_t notify_register_check(const char *, int *), notify_cancel(int);
uint32_t notify_register_dispatch(const char *, int *, dispatch_queue_t, void (^)(int));

struct timespec { long tv_sec, tv_nsec; };
uint64_t clock_gettime_nsec_np(int);
/* Darwin sys/event.h packs kevent at four-byte alignment. */
#pragma pack(push,4)
struct kevent { uintptr_t ident; int16_t filter; uint16_t flags; uint32_t fflags; intptr_t data; void *udata; };
#pragma pack(pop)
int kqueue(void), pipe(int [2]), close(int);
int kevent(int, const struct kevent *, int, struct kevent *, int, const struct timespec *);
long read(int, void *, size_t), write(int, const void *, size_t);
int mkstemp(char *), unlink(const char *), getpid(void);
int fsetxattr(int, const char *, const void *, size_t, uint32_t, int), fremovexattr(int, const char *, int);
long fgetxattr(int, const char *, void *, size_t, uint32_t, int), flistxattr(int, char *, size_t, int);
int proc_pid_rusage(int, int, void *);

@interface NSObject (CTSComparison)
+ (Class)class;
- (BOOL)isKindOfClass:(Class)cls;
- (BOOL)isEqual:(id)other;
@end
@interface NSString : NSObject
+ (instancetype)stringWithUTF8String:(const char *)text;
- (BOOL)hasPrefix:(NSString *)prefix;
- (const char *)UTF8String;
@end
@interface NSUUID : NSObject
+ (instancetype)UUID;
- (NSString *)UUIDString;
@end
@interface NSData : NSObject
+ (instancetype)dataWithBytes:(const void *)bytes length:(NSUInteger)length;
@end
@interface NSDictionary : NSObject
+ (instancetype)dictionaryWithObjects:(const id [])objects forKeys:(const id [])keys count:(NSUInteger)count;
- (id)objectForKey:(id)key;
@end
extern NSString *const kSecClass, *const kSecClassGenericPassword, *const kSecAttrAccount,
                *const kSecAttrService, *const kSecAttrAccessGroup, *const kSecValueData, *const kSecReturnData, *const kSecReturnAttributes;
extern const void *const kCFBooleanTrue;
int SecItemAdd(NSDictionary *, const void **), SecItemCopyMatching(NSDictionary *, const void **), SecItemDelete(NSDictionary *);
@interface UTType : NSObject
+ (instancetype)typeWithFilenameExtension:(NSString *)extension conformingToType:(UTType *)type;
- (NSString *)identifier;
- (BOOL)conformsToType:(UTType *)type;
@end
extern UTType *const UTTypeData;
@interface AVAudioSession : NSObject
+ (instancetype)sharedInstance;
- (double)outputLatency;
- (double)sampleRate;
@end

/* Network objects are OS_OBJECTs: ARC owns the +1 monitor and the block captures. */
@protocol OS_nw_path_monitor @end
@protocol OS_nw_path @end
typedef id<OS_nw_path_monitor> nw_path_monitor_t;
typedef id<OS_nw_path> nw_path_t;
nw_path_monitor_t nw_path_monitor_create(void) __attribute__((ns_returns_retained));
void nw_path_monitor_set_queue(nw_path_monitor_t, dispatch_queue_t);
void nw_path_monitor_set_update_handler(nw_path_monitor_t, void (^)(nw_path_t));
void nw_path_monitor_start(nw_path_monitor_t), nw_path_monitor_cancel(nw_path_monitor_t);
int nw_path_get_status(nw_path_t);
bool nw_path_uses_interface_type(nw_path_t, int);
/* sockaddr_in on Darwin has a leading byte length. Querying the route sends no packets. */
struct ipv4_address { uint8_t length, family; uint16_t port; uint8_t address[4], padding[8]; };
const void *SCNetworkReachabilityCreateWithAddress(const void *, const struct ipv4_address *);
unsigned char SCNetworkReachabilityGetFlags(const void *, uint32_t *);
void CFRelease(const void *);

@class NSError;
@interface NSBundle : NSObject
+ (instancetype)mainBundle;
+ (instancetype)bundleWithPath:(NSString *)path;
- (NSString *)pathForResource:(NSString *)name ofType:(NSString *)type;
@end
@protocol MTLDevice
- (id)newDefaultLibraryWithBundle:(NSBundle *)bundle error:(NSError **)error;
@end
id<MTLDevice> MTLCreateSystemDefaultDevice(void) __attribute__((ns_returns_retained));
@interface NSRunLoop : NSObject
+ (instancetype)mainRunLoop;
@end
extern NSString *const NSRunLoopCommonModes;
@interface NSTimer : NSObject
+ (NSTimer *)scheduledTimerWithTimeInterval:(double)seconds repeats:(BOOL)repeats block:(void (^)(NSTimer *))block;
@end
@interface CADisplayLink : NSObject
+ (instancetype)displayLinkWithTarget:(id)target selector:(SEL)selector;
- (void)addToRunLoop:(NSRunLoop *)loop forMode:(NSString *)mode;
- (double)timestamp;
- (void)invalidate;
@end
typedef struct { double x, y; } CGPoint;
typedef struct { double width, height; } CGSize;
typedef struct { CGPoint origin; CGSize size; } CGRect;
@interface UIView (CTSGeometry)
- (CGRect)bounds;
- (instancetype)initWithFrame:(CGRect)frame;
@end
@interface UIScrollView : UIView
@property(nonatomic) CGSize contentSize;
@property(nonatomic) CGPoint contentOffset;
@property(nonatomic) long contentInsetAdjustmentBehavior;
@property(nonatomic) BOOL bounces;
- (void)setContentOffset:(CGPoint)offset animated:(BOOL)animated;
@end
