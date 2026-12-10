/* Public arm64 iOS ABI. Do not pick up the build host's Foundation headers. */
#include <stddef.h>
#include <stdint.h>

int printf(const char *, ...) __attribute__((format(printf, 1, 2)));
int snprintf(char *, size_t, const char *, ...) __attribute__((format(printf, 3, 4)));
struct __sFILE;
int fflush(struct __sFILE *);
char *getenv(const char *);
int strncmp(const char *, const char *, size_t);
int strcmp(const char *, const char *);
int *__error(void);
#define errno (*__error())
void *dlsym(void *, const char *);
#define RTLD_DEFAULT ((void *)-2)

#define AF_INET 2
#define SOCK_STREAM 1
struct sockaddr { uint8_t sa_len, sa_family; char sa_data[14]; };
struct sockaddr_in {
    uint8_t sin_len, sin_family;
    uint16_t sin_port;
    struct { uint32_t s_addr; } sin_addr;
    uint8_t sin_zero[8];
};
int socket(int, int, int);
int connect(int, const struct sockaddr *, unsigned int);
int close(int);

/* Darwin <netdb.h> puts ai_canonname before ai_addr. */
#define AI_NUMERICHOST 0x4
#define AI_NUMERICSERV 0x1000
struct addrinfo {
    int ai_flags, ai_family, ai_socktype, ai_protocol;
    unsigned int ai_addrlen;
    char *ai_canonname;
    struct sockaddr *ai_addr;
    struct addrinfo *ai_next;
};
struct ifaddrs {
    struct ifaddrs *ifa_next;
    char *ifa_name;
    unsigned int ifa_flags;
    struct sockaddr *ifa_addr, *ifa_netmask, *ifa_dstaddr;
    void *ifa_data;
};
#define IFF_UP 0x1
#define IFF_LOOPBACK 0x8

typedef struct dispatch_queue_s *dispatch_queue_t;
dispatch_queue_t dispatch_get_global_queue(long, unsigned long);
void dispatch_async_f(dispatch_queue_t, void *, void (*)(void *));
typedef struct dispatch_semaphore_s *dispatch_semaphore_t;
dispatch_semaphore_t dispatch_semaphore_create(long);
long dispatch_semaphore_wait(dispatch_semaphore_t, uint64_t);
long dispatch_semaphore_signal(dispatch_semaphore_t);
uint64_t dispatch_time(uint64_t, int64_t);
#define DISPATCH_TIME_NOW 0
#define NSEC_PER_SEC 1000000000LL

#define nil ((id)0)
@class NSString;
__attribute__((objc_root_class))
@interface NSObject { Class isa; }
+ (Class)class;
+ (instancetype)new;
- (_Bool)isKindOfClass:(Class)cls;
- (_Bool)isEqual:(id)other;
- (NSString *)description;
@end

@interface NSString : NSObject
+ (instancetype)stringWithUTF8String:(const char *)s;
- (NSString *)stringByAppendingPathComponent:(NSString *)component;
- (long)caseInsensitiveCompare:(NSString *)other;
- (const char *)UTF8String;
@end
@interface NSDictionary : NSObject
+ (instancetype)dictionary;
+ (instancetype)dictionaryWithObject:(id)object forKey:(id)key;
+ (instancetype)dictionaryWithContentsOfFile:(NSString *)path;
- (id)objectForKey:(id)key;
- (unsigned long)count;
@end
@interface NSError : NSObject
- (NSString *)domain;
- (long)code;
- (NSDictionary *)userInfo;
@end
typedef const struct __CFAllocator *CFAllocatorRef;
typedef const struct __CFString *CFStringRef;
typedef struct __CFReadStream *CFReadStreamRef;
typedef struct __CFWriteStream *CFWriteStreamRef;
@interface NSStream : NSObject
- (void)open;
- (void)close;
- (NSError *)streamError;
@end
@interface NSInputStream : NSStream
- (long)read:(uint8_t *)buffer maxLength:(unsigned long)length;
@end
@interface NSOutputStream : NSStream
- (long)write:(const uint8_t *)buffer maxLength:(unsigned long)length;
@end
@interface NSURL : NSObject
+ (instancetype)URLWithString:(NSString *)s;
@end
@interface NSURLResponse : NSObject
- (long long)expectedContentLength;
@end
@interface NSHTTPURLResponse : NSURLResponse
- (long)statusCode;
- (NSString *)valueForHTTPHeaderField:(NSString *)field;
@end
@class NSData, NSURLRequest, NSURLSessionTask, NSOperationQueue;
@interface NSData : NSObject
+ (instancetype)dataWithBytes:(const void *)bytes length:(unsigned long)length;
+ (instancetype)dataWithContentsOfFile:(NSString *)path;
- (unsigned long)length;
- (const void *)bytes;
@end
@interface NSMutableData : NSData
+ (instancetype)dataWithCapacity:(unsigned long)capacity;
- (void)appendData:(NSData *)data;
@end
@interface NSDate : NSObject
@end
@interface NSJSONSerialization : NSObject
+ (id)JSONObjectWithData:(NSData *)data options:(unsigned long)options error:(NSError **)error;
@end
@protocol NSURLSessionDelegate @end
@protocol NSURLSessionTaskDelegate <NSURLSessionDelegate> @end
@protocol NSURLSessionDataDelegate <NSURLSessionTaskDelegate> @end
@interface NSArray : NSObject
+ (instancetype)arrayWithObject:(id)object;
- (unsigned long)count;
- (id)objectAtIndex:(unsigned long)index;
@end
@interface NSMutableArray : NSArray
- (void)addObject:(id)object;
@end
@interface NSURLSessionTaskMetrics : NSObject
- (NSArray *)transactionMetrics;
@end
@interface NSURLSessionTaskTransactionMetrics : NSObject
- (_Bool)isProxyConnection;
- (id)domainLookupStartDate;
- (id)connectStartDate;
- (id)secureConnectionStartDate;
- (id)secureConnectionEndDate;
- (id)responseStartDate;
@end
@interface NSURLSessionConfiguration : NSObject
+ (instancetype)ephemeralSessionConfiguration;
- (void)setConnectionProxyDictionary:(NSDictionary *)dict;
- (void)setHTTPAdditionalHeaders:(NSDictionary *)headers;
- (void)setURLCache:(id)cache;
- (void)setTimeoutIntervalForRequest:(double)seconds;
- (void)setTimeoutIntervalForResource:(double)seconds;
@end
@interface NSURLSessionDataTask : NSObject
- (void)resume;
- (void)cancel;
@end
@interface NSURLSession : NSObject
+ (instancetype)sessionWithConfiguration:(NSURLSessionConfiguration *)configuration
                                delegate:(id<NSURLSessionDelegate>)delegate delegateQueue:(NSOperationQueue *)queue;
- (NSURLSessionDataTask *)dataTaskWithURL:(NSURL *)url;
- (NSURLSessionDataTask *)dataTaskWithURL:(NSURL *)url
                        completionHandler:(void (^)(NSData *, NSURLResponse *, NSError *))handler;
- (void)invalidateAndCancel;
@end
