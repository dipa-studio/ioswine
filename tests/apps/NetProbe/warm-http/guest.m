#import "../FixtureAPI.h"

@interface NSURLSessionConfiguration (WarmHttp)
- (void)setHTTPMaximumConnectionsPerHost:(long)count;
- (long)HTTPMaximumConnectionsPerHost;
- (void)setRequestCachePolicy:(unsigned long)policy;
- (void)setURLCache:(id)cache;
- (void)setHTTPAdditionalHeaders:(NSDictionary *)headers;
@end
@interface NSDictionary (WarmHttp)
+ (instancetype)dictionaryWithObjects:(const id [])objects forKeys:(const id [])keys count:(unsigned long)count;
@end
@interface NSHTTPURLResponse (WarmHttp)
- (NSString *)valueForHTTPHeaderField:(NSString *)field;
@end
@interface NSURL (WarmHttp)
- (NSString *)lastPathComponent;
@end
@interface NSURLRequest : NSObject
- (NSURL *)URL;
@end
@interface NSURLSessionTask : NSObject
- (NSURLRequest *)originalRequest;
@end
@interface NSURLSessionTaskTransactionMetrics (WarmHttp)
- (_Bool)isReusedConnection;
- (NSString *)networkProtocolName;
- (id)localPort;
@end
/* Only the separate 105-request stress arm enables transaction diagnostics.
 * Server receipts remain authoritative if CFNetwork does not provide metrics. */
@interface StressMetrics : NSObject <NSURLSessionTaskDelegate> @end
@implementation StressMetrics
- (void)URLSession:(NSURLSession *)session task:(NSURLSessionTask *)task didFinishCollectingMetrics:(NSURLSessionTaskMetrics *)metrics {
    (void)session;
    NSArray *tx = [metrics transactionMetrics];
    for (unsigned long j = 0; j < [tx count]; j++) {
        NSURLSessionTaskTransactionMetrics *t = [tx objectAtIndex:j];
        if (![t isReusedConnection] || [t connectStartDate] || [t isProxyConnection])
            printf("WHX TX seq=%s transaction=%lu reused=%d connectStart=%d proxy=%d protocol=%s localPort=%s\n",
                   [[[[task originalRequest] URL] lastPathComponent] UTF8String] ?: "?", j,
                   [t isReusedConnection], [t connectStartDate] != nil, [t isProxyConnection],
                   [[t networkProtocolName] UTF8String] ?: "?", [[[t localPort] description] UTF8String] ?: "?");
    }
}
@end
struct timebase { uint32_t numer, denom; };
int mach_timebase_info(struct timebase *);
uint64_t mach_absolute_time(void);
int memcmp(const void *, const void *, size_t);

enum { BLOCK_TOTAL = 150, STRESS_TOTAL = 105 };
static dispatch_semaphore_t done;
static uint64_t completed;
static char expected[96];
static int expected_size, valid, connection, ordinal;

static int number(const char *s, int max) {
    if (!s || !*s) return -1;
    int n = 0;
    for (; *s; s++) {
        if (*s < '0' || *s > '9' || n > (max - (*s - '0')) / 10) return -1;
        n = n * 10 + *s - '0';
    }
    return n <= max ? n : -1;
}

int main(int argc, char **argv) { @autoreleasepool {
    if (argc != 4 && argc != 5) return 2;
    const char *plan = argc == 5 ? argv[4] : "stress";
    if (strcmp(plan, "blocks") && strcmp(plan, "stress")) return 2;
    int total = !strcmp(plan, "blocks") ? BLOCK_TOTAL : STRESS_TOTAL;
    const char *tag = argv[1], *arm = argv[2];
    int port = number(argv[3], 65535);
    if (!tag[0] || port <= 0 || (strcmp(arm, "g1") && strcmp(arm, "g2"))) return 2;
    for (unsigned i = 0; tag[i]; i++)
        if (i >= 24 || !((tag[i] >= 'a' && tag[i] <= 'z') || (tag[i] >= '0' && tag[i] <= '9'))) return 2;
    struct timebase tb;
    if (mach_timebase_info(&tb) != 0 || !tb.numer || !tb.denom) return 3;
    NSURLSessionConfiguration *cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
    [cfg setHTTPMaximumConnectionsPerHost:1];
    if ([cfg HTTPMaximumConnectionsPerHost] != 1) return 3;
    [cfg setURLCache:nil];
    [cfg setRequestCachePolicy:1 /* NSURLRequestReloadIgnoringLocalCacheData */];
    id keys[] = {@"Cache-Control", @"Accept-Encoding"};
    id values[] = {@"no-cache, no-store", @"identity"};
    [cfg setHTTPAdditionalHeaders:[NSDictionary dictionaryWithObjects:values forKeys:keys count:2]];
    [cfg setConnectionProxyDictionary:[NSDictionary dictionary]];
    [cfg setTimeoutIntervalForRequest:10];
    [cfg setTimeoutIntervalForResource:12];
    StressMetrics *metrics = total == STRESS_TOTAL ? [StressMetrics new] : nil;
    NSURLSession *session = [NSURLSession sessionWithConfiguration:cfg delegate:metrics delegateQueue:nil];
    done = dispatch_semaphore_create(0);
    if (!session || !done) return 3;
    printf("WHX NSURLSession maxConnectionsPerHost=%ld serial=1\n", [cfg HTTPMaximumConnectionsPerHost]);
    printf("WH START guest %s %s 127.0.0.1 %d %s\n", tag, arm, port, plan);
    fflush(NULL);
    uint64_t ns[BLOCK_TOTAL];
    int ids[BLOCK_TOTAL], ordinals[BLOCK_TOTAL];
    for (int i = 0; i < total; i++) { @autoreleasepool {
        char url[128];
        snprintf(url, sizeof(url), "http://127.0.0.1:%d/warm/%s/%s/%d", port, tag, arm, i);
        expected_size = snprintf(expected, sizeof(expected), "warm-http %s %s %d\n", tag, arm, i);
        NSURLSessionDataTask *task = [session dataTaskWithURL:[NSURL URLWithString:[NSString stringWithUTF8String:url]]
            completionHandler:^(NSData *data, NSURLResponse *response, NSError *error) {
                completed = mach_absolute_time(); // Full body delivered, before parsing or logging.
                NSHTTPURLResponse *http = [response isKindOfClass:[NSHTTPURLResponse class]] ? (NSHTTPURLResponse *)response : nil;
                valid = !error && [http statusCode] == 200 && [data length] == (unsigned)expected_size &&
                        !memcmp([data bytes], expected, expected_size);
                connection = number([[http valueForHTTPHeaderField:@"X-Warm-Connection"] UTF8String], 1024);
                ordinal = number([[http valueForHTTPHeaderField:@"X-Warm-Ordinal"] UTF8String], BLOCK_TOTAL);
                if (!valid) printf("WH FAIL guest response status=%ld error=%s/%ld\n", [http statusCode],
                                   [[error domain] UTF8String] ?: "none", [error code]);
                dispatch_semaphore_signal(done);
            }];
        if (!task) return 3;
        uint64_t start = mach_absolute_time();
        [task resume];
        if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 15 * NSEC_PER_SEC))) {
            printf("WH FAIL guest timeout seq=%d\n", i);
            return 4;
        }
        if (!valid || connection <= 0 || ordinal < 0 || completed <= start) {
            printf("WH FAIL guest seq=%d connection=%d ordinal=%d\n", i, connection, ordinal);
            return 5;
        }
        ns[i] = (completed - start) * tb.numer / tb.denom;
        ids[i] = connection;
        ordinals[i] = ordinal;
    } }
    [session invalidateAndCancel];
    for (int i = 0; i < total; i++) printf("WH SAMPLE %s %s %d %d %d %llu\n", tag, arm, i, ids[i], ordinals[i], (unsigned long long)ns[i]);
    printf("WH END %s %s\n", tag, arm);
    return 0;
} }
