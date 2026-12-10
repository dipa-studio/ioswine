#import "FixtureAPI.h"

#define FIXTURE_PATH "/fixture.json"
#define PUBLIC_URL "https://jsonplaceholder.typicode.com/todos/1"
#define LARGE_PATH "/crates/linux-raw-sys/linux-raw-sys-0.12.1.crate"
#define LARGE_URL "https://static.crates.io" LARGE_PATH
#define LARGE_BYTES 3006116UL
#define LARGE_SHA256 "32a66949e030da00e8c7d4434b251670a91556f4144941d37452769c25d58a53"
#define LOG(fmt, ...) do { printf("NetProbe: " fmt "\n", ##__VA_ARGS__); fflush(NULL); } while (0)

/* localhost is the only DNS name allowed, and only for the TLS identity test. */
static int endpoint_port(const char *url, _Bool *https, _Bool *named) {
    if (!url) return 0;
    if (strncmp(url, "https://", 8) == 0) {
        *https = 1;
        url += 8;
    } else if (strncmp(url, "http://", 7) == 0) {
        *https = 0;
        url += 7;
    } else return 0;
    const char *p;
    if (strncmp(url, "127.0.0.1:", 10) == 0) p = url + 10;
    else if (*https && strncmp(url, "localhost:", 10) == 0) {
        *named = 1;
        p = url + 10;
    } else return 0;
    if (*p < '1' || *p > '9') return 0;
    int port = 0;
    while (*p >= '0' && *p <= '9') {
        port = port * 10 + (*p++ - '0');
        if (port > 65535) return 0;
    }
    return strcmp(p, FIXTURE_PATH) == 0 ? port : 0;
}

static int tcp_probe(const struct sockaddr_in *peer) {
    LOG("tcp connect 127.0.0.1:%u", (unsigned)__builtin_bswap16(peer->sin_port));
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        LOG("tcp FAIL socket errno=%d", errno);
        return 10;
    }
    if (connect(fd, (const struct sockaddr *)peer, sizeof(*peer)) < 0) {
        int err = errno;
        close(fd);
        LOG("tcp FAIL connect errno=%d", err);
        return 10;
    }
    close(fd);
    LOG("tcp OK");
    return 0;
}

static int resolver_probe(const char *host, int flags, int port) {
    int (*getaddrinfo)(const char *, const char *, const struct addrinfo *, struct addrinfo **) =
        dlsym(RTLD_DEFAULT, "getaddrinfo");
    void (*freeaddrinfo)(struct addrinfo *) = dlsym(RTLD_DEFAULT, "freeaddrinfo");
    if (!getaddrinfo || !freeaddrinfo) {
        LOG("getaddrinfo/freeaddrinfo missing guest export");
        return 16;
    }
    char service[6];
    snprintf(service, sizeof(service), "%d", port);
    struct addrinfo hints = {.ai_family = AF_INET, .ai_socktype = SOCK_STREAM,
                             .ai_flags = flags | AI_NUMERICSERV};
    struct addrinfo *list = NULL;
    LOG("getaddrinfo host=%s port=%d flags=0x%x", host, port, hints.ai_flags);
    int eai = getaddrinfo(host, service, &hints, &list);
    if (eai) {
        if (eai == 11 /* Darwin EAI_SYSTEM */) LOG("getaddrinfo EAI_SYSTEM errno=%d", errno);
        LOG("getaddrinfo host=%s eai=%d", host, eai);
        return 16;
    }
    /* Connect with the returned address only if it is the exact fixture. */
    int result = 16;
    for (struct addrinfo *ai = list; ai; ai = ai->ai_next) {
        if (ai->ai_family != AF_INET || ai->ai_socktype != SOCK_STREAM ||
            !ai->ai_addr || ai->ai_addrlen != sizeof(struct sockaddr_in)) continue;
        const struct sockaddr_in *peer = (const struct sockaddr_in *)ai->ai_addr;
        if (peer->sin_len != sizeof(*peer) || peer->sin_family != AF_INET ||
            peer->sin_addr.s_addr != __builtin_bswap32(0x7f000001u) ||
            peer->sin_port != __builtin_bswap16((uint16_t)port)) continue;
        LOG("getaddrinfo host=%s eai=0 matched=127.0.0.1:%d", host, port);
        result = tcp_probe(peer);
        break;
    }
    if (result == 16) LOG("getaddrinfo host=%s eai=0 no matching fixture address; no connect", host);
    if (list) freeaddrinfo(list);
    return result;
}

static int interface_probe(void) {
    int (*getifaddrs)(struct ifaddrs **) = dlsym(RTLD_DEFAULT, "getifaddrs");
    void (*freeifaddrs)(struct ifaddrs *) = dlsym(RTLD_DEFAULT, "freeifaddrs");
    if (!getifaddrs || !freeifaddrs) {
        LOG("getifaddrs/freeifaddrs missing guest export");
        return 17;
    }
    struct ifaddrs *list = NULL;
    if (getifaddrs(&list) < 0) {
        LOG("getifaddrs FAIL errno=%d", errno);
        return 17;
    }
    unsigned ipv4 = 0, loopback = 0, up_loopback = 0;
    for (struct ifaddrs *ifp = list; ifp; ifp = ifp->ifa_next) {
        const struct sockaddr *sa = ifp->ifa_addr;
        if (!sa || sa->sa_family != AF_INET || sa->sa_len != sizeof(struct sockaddr_in)) continue;
        ipv4++;
        const struct sockaddr_in *addr = (const struct sockaddr_in *)sa;
        if (addr->sin_addr.s_addr == __builtin_bswap32(0x7f000001u)) {
            loopback++;
            if ((ifp->ifa_flags & (IFF_UP | IFF_LOOPBACK)) == (IFF_UP | IFF_LOOPBACK)) up_loopback++;
        }
    }
    if (list) freeifaddrs(list);
    LOG("getifaddrs ipv4=%u fixture-address=%u up-loopback=%u", ipv4, loopback, up_loopback);
    return up_loopback ? 0 : 17;
}

static int check_json(NSData *data) {
    NSError *error = nil;
    id json = data ? [NSJSONSerialization JSONObjectWithData:data options:0 error:&error] : nil;
    if (!json) {
        LOG("json FAIL missing or invalid data (code=%ld)", [error code]);
        return 15;
    }
    if (![json isKindOfClass:[NSDictionary class]] || [json count] != 1 ||
        ![[json objectForKey:@"fixture"] isEqual:@"ioswine-loopback-v1"]) {
        LOG("json FAIL unexpected document");
        return 15;
    }
    LOG("json OK fixture=ioswine-loopback-v1");
    return 0;
}

/* A numeric CF socket-stream endpoint, with neither HTTP proxy negotiation nor
 * a URL loader. Require an actual response from the same fixture port. */
static int cfstream_probe(int port) {
    void (*create_pair)(CFAllocatorRef, CFStringRef, uint32_t, CFReadStreamRef *, CFWriteStreamRef *) =
        dlsym(RTLD_DEFAULT, "CFStreamCreatePairWithSocketToHost");
    if (!create_pair) {
        LOG("CFStreamCreatePairWithSocketToHost missing guest export");
        return 18;
    }
    CFReadStreamRef reader = NULL;
    CFWriteStreamRef writer = NULL;
    LOG("cfstream create pair");
    create_pair(NULL, (__bridge CFStringRef)@"127.0.0.1", (uint32_t)port, &reader, &writer);
    NSInputStream *input = (__bridge_transfer NSInputStream *)reader;
    NSOutputStream *output = (__bridge_transfer NSOutputStream *)writer;
    if (!input || !output) {
        LOG("cfstream FAIL creating pair");
        return 18;
    }
    char request[128];
    int length = snprintf(request, sizeof(request), "GET " FIXTURE_PATH " HTTP/1.0\r\n"
                          "Host: 127.0.0.1:%d\r\nUser-Agent: NetProbe-CFStream\r\n\r\n", port);
    LOG("cfstream open input");
    [input open];
    LOG("cfstream open output");
    [output open];
    LOG("cfstream write request");
    long sent = 0;
    while (sent < length) {
        long n = [output write:(const uint8_t *)request + sent maxLength:length - sent];
        if (n <= 0) break;
        sent += n;
    }
    /* HTTP/1.0 fixture closes after the body. Bound the entire response and
     * wait for EOF, so a valid prefix cannot hide truncation or trailing data. */
    char response[4096];
    size_t received = 0;
    long n = -1;
    if (sent == length) LOG("cfstream read response");
    while (sent == length && received < sizeof(response)) {
        n = [input read:(uint8_t *)response + received maxLength:sizeof(response) - received];
        if (n <= 0) break;
        received += (size_t)n;
    }
    size_t start = 0;
    for (size_t i = 0; i + 4 <= received; i++) {
        if (!strncmp(response + i, "\r\n\r\n", 4)) { start = i + 4; break; }
    }
    int result = 18;
    if (n == 0 && start >= 16 && (response[12] == ' ' || response[12] == '\r') &&
        (!strncmp(response, "HTTP/1.0 200", 12) || !strncmp(response, "HTTP/1.1 200", 12))) {
        LOG("cfstream HTTP 200 path=" FIXTURE_PATH);
        result = check_json([NSData dataWithBytes:response + start length:received - start]);
    } else {
        NSError *error = [output streamError] ?: [input streamError];
        LOG("cfstream FAIL sent=%ld response-bytes=%zu domain=%s code=%ld", sent, received,
            [[error domain] UTF8String] ?: "(none)", [error code]);
    }
    [input close];
    [output close];
    return result;
}

/* Run one control in a fresh process; a stuck synchronous resolver or stream
 * must not suppress the other arms or leave callbacks pointing at a dead stack. */
static struct {
    const char *mode;
    int port, result;
    dispatch_semaphore_t done;
} control;

static void run_control(void *unused) {
    (void)unused;
    @autoreleasepool {
        if (!strcmp(control.mode, "numeric")) control.result = resolver_probe("127.0.0.1", AI_NUMERICHOST, control.port);
        else if (!strcmp(control.mode, "localhost")) control.result = resolver_probe("localhost", 0, control.port);
        else if (!strcmp(control.mode, "interfaces")) control.result = interface_probe();
        else control.result = cfstream_probe(control.port);
    }
    dispatch_semaphore_signal(control.done);
}

static int control_probe(const char *mode, int port) {
    if (strcmp(mode, "numeric") && strcmp(mode, "localhost") &&
        strcmp(mode, "interfaces") && strcmp(mode, "cfstream")) {
        LOG("invalid IOSWINE_NET_FIXTURE_PROBE; use urlsession, numeric, localhost, interfaces or cfstream");
        return 2;
    }
    control.mode = mode;
    control.port = port;
    control.done = dispatch_semaphore_create(0);
    dispatch_queue_t queue = dispatch_get_global_queue(0, 0);
    if (!queue || !control.done) {
        LOG("control=%s FAIL dispatch setup", mode);
        return 11;
    }
    LOG("control=%s begin port=%d", mode, port);
    dispatch_async_f(queue, NULL, run_control);
    if (dispatch_semaphore_wait(control.done, dispatch_time(DISPATCH_TIME_NOW, 20 * NSEC_PER_SEC))) {
        LOG("control=%s FAIL no completion within 20s", mode);
        return 19;
    }
    LOG("control=%s rc=%d", mode, control.result);
    return control.result;
}

@interface LoopbackDelegate : NSObject <NSURLSessionTaskDelegate> @end
@implementation LoopbackDelegate
- (void)URLSession:(NSURLSession *)session task:(NSURLSessionTask *)task
        didFinishCollectingMetrics:(NSURLSessionTaskMetrics *)metrics {
    NSArray *transactions = [metrics transactionMetrics];
    LOG("urlsession transactions=%lu", [transactions count]);
    for (unsigned long i = 0; i < [transactions count]; i++) {
        NSURLSessionTaskTransactionMetrics *m = [transactions objectAtIndex:i];
        LOG("transaction=%lu proxy=%d dns-start=%d connect-start=%d response-start=%d tls-start=%d tls-end=%d", i,
            [m isProxyConnection], [m domainLookupStartDate] != nil,
            [m connectStartDate] != nil, [m responseStartDate] != nil,
            [m secureConnectionStartDate] != nil, [m secureConnectionEndDate] != nil);
    }
}
- (void)URLSession:(NSURLSession *)session task:(NSURLSessionTask *)task
        willPerformHTTPRedirection:(NSHTTPURLResponse *)response newRequest:(NSURLRequest *)request
        completionHandler:(void (^)(NSURLRequest *))completion {
    LOG("http redirect refused status=%ld", [response statusCode]);
    completion(nil);
}
@end

static void log_error_detail(NSDictionary *info, NSString *key) {
    __attribute__((objc_precise_lifetime)) NSString *text = [[info objectForKey:key] description];
    if (text) LOG("  %s=%.384s", [key UTF8String], [text UTF8String]);
}

static int https_error(NSError *error) {
    if (![[error domain] isEqual:@"NSURLErrorDomain"]) return 13;
    switch ([error code]) {
    case -1003: case -1006:  /* CannotFindHost, DNSLookupFailed */
        LOG("https host lookup failed");
        return 20;
    case -1200: case -1205: case -1206:  /* secure connection or client certificate */
        LOG("https TLS failure; no specific server-certificate error");
        return 21;
    case -1201: case -1202: case -1203: case -1204:  /* date, untrusted, unknown root, not yet valid */
        LOG("https server certificate refused");
        return 22;
    default:
        return 13;
    }
}

/* The captured peer array deliberately omits ISRG Root X1. Only inspect the
 * terminal certificate after Security has evaluated the policy with its own store. */
static _Bool public_chain_ends_at_x1(void *trust) {
    void *(*copy_chain)(void *) = dlsym(RTLD_DEFAULT, "SecTrustCopyCertificateChain");
    void *(*copy_der)(const void *) = dlsym(RTLD_DEFAULT, "SecCertificateCopyData");
    uint8_t *(*sha256)(const void *, unsigned, uint8_t *) = dlsym(RTLD_DEFAULT, "CC_SHA256");
    if (!copy_chain || !copy_der || !sha256) return 0;
    NSArray *chain = (__bridge_transfer NSArray *)copy_chain(trust);
    if (![chain count]) return 0;
    id terminal = [chain objectAtIndex:[chain count] - 1];
    NSData *der = (__bridge_transfer NSData *)copy_der((__bridge const void *)terminal);
    if (![der length] || [der length] > 65536) return 0;
    const uint8_t expected[32] = {
        0x96,0xbc,0xec,0x06,0x26,0x49,0x76,0xf3,0x74,0x60,0x77,0x9a,0xcf,0x28,0xc5,0xa7,
        0xcf,0xe8,0xa3,0xc0,0xaa,0xe1,0x1a,0x8f,0xfc,0xee,0x05,0xc0,0xbd,0xdf,0x08,0xc6
    };
    uint8_t digest[32];
    if (!sha256([der bytes], (unsigned)[der length], digest)) return 0;
    return __builtin_memcmp(digest, expected, sizeof(digest)) == 0;
}

/* Standalone diagnostic: never shares a trust object with NSURLSession. One
 * fresh trust per process. These C objects live until this one-shot probe exits. */
static int trust_probe(const char *mode) {
    @autoreleasepool {
        void *(*cert_create)(CFAllocatorRef, const void *) = dlsym(RTLD_DEFAULT, "SecCertificateCreateWithData");
        void *(*ssl_policy)(_Bool, CFStringRef) = dlsym(RTLD_DEFAULT, "SecPolicyCreateSSL");
        int (*trust_create)(const void *, const void *, void **) = dlsym(RTLD_DEFAULT, "SecTrustCreateWithCertificates");
        int (*set_anchors)(void *, const void *) = dlsym(RTLD_DEFAULT, "SecTrustSetAnchorCertificates");
        int (*anchors_only)(void *, _Bool) = dlsym(RTLD_DEFAULT, "SecTrustSetAnchorCertificatesOnly");
        int (*allow_fetch)(void *, _Bool) = dlsym(RTLD_DEFAULT, "SecTrustSetNetworkFetchAllowed");
        _Bool (*evaluate)(void *, void **) = dlsym(RTLD_DEFAULT, "SecTrustEvaluateWithError");
        if (!cert_create || !ssl_policy || !trust_create || !set_anchors || !anchors_only || !allow_fetch || !evaluate) {
            LOG("trust missing Security export");
            return 24;
        }
        const char *directory = getenv("IOSWINE_NET_FIXTURE_CERTS");
        if (!directory || !*directory) {
            LOG("set IOSWINE_NET_FIXTURE_CERTS to the public DER directory");
            return 2;
        }
        NSString *dir = [NSString stringWithUTF8String:directory];
        _Bool public_chain = !strncmp(mode, "trust-public", 12);
        _Bool anchored = !public_chain && strcmp(mode, "trust-default") != 0;
        _Bool wrong = !strcmp(mode, "trust-wrong-name") || !strcmp(mode, "trust-public-wrong-name");
        _Bool expired = !strcmp(mode, "trust-public-expired");
        _Bool incomplete = !strcmp(mode, "trust-public-incomplete");
        NSString *host = public_chain ? @"valid-isrgrootx1.letsencrypt.org" : @"localhost";
        if (wrong) host = @"wrong.invalid";
        void *policy = ssl_policy(1, (__bridge CFStringRef)host);
        if (!policy) return 24;
        id certificates = nil, ca = nil;
        NSDate *date = nil;
        if (public_chain) {
            NSDictionary *fixture = [NSDictionary dictionaryWithContentsOfFile:
                [dir stringByAppendingPathComponent:@"public-chain.plist"]];
            NSArray *peer = [fixture objectForKey:@"peer"];
            date = [fixture objectForKey:expired ? @"expired" : @"date"];
            if (![peer isKindOfClass:[NSArray class]] || [peer count] < 2 || [peer count] > 8 ||
                ![date isKindOfClass:[NSDate class]]) return 24;
            NSMutableArray *list = [NSMutableArray new];
            unsigned long count = incomplete ? 1 : [peer count];
            for (unsigned long i = 0; i < count; ++i) {
                NSData *bytes = [peer objectAtIndex:i];
                if (![bytes isKindOfClass:[NSData class]] || ![bytes length] || [bytes length] > 65536) return 24;
                id cert = (__bridge_transfer id)cert_create(NULL, (__bridge const void *)bytes);
                if (!cert) return 24;
                [list addObject:cert];
            }
            certificates = list;
            LOG("public peer-certificates=%lu supplied-anchors=0", count);
        } else {
            NSData *leaf = [NSData dataWithContentsOfFile:[dir stringByAppendingPathComponent:@"leaf.der"]];
            if (leaf) certificates = (__bridge_transfer id)cert_create(NULL, (__bridge const void *)leaf);
            if (anchored) {
                NSData *root = [NSData dataWithContentsOfFile:[dir stringByAppendingPathComponent:@"ca.der"]];
                if (root) ca = (__bridge_transfer id)cert_create(NULL, (__bridge const void *)root);
            }
            if (!certificates || (anchored && !ca)) return 24;
        }
        void *trust = NULL;
        int status = trust_create((__bridge const void *)certificates, policy, &trust);
        LOG("SecTrustCreateWithCertificates status=%d", status);
        if (status || !trust) return 24;
        status = allow_fetch(trust, 0);
        LOG("SecTrustSetNetworkFetchAllowed(false) status=%d", status);
        if (status) return 24;
        if (public_chain) {
            int (*set_date)(void *, const void *) = dlsym(RTLD_DEFAULT, "SecTrustSetVerifyDate");
            if (!set_date) return 24;
            status = set_date(trust, (__bridge const void *)date);
            LOG("SecTrustSetVerifyDate(%s) status=%d", expired ? "expired-leaf" : "capture", status);
            if (status) return 24;
        }
        if (anchored) {
            NSArray *anchors = [NSArray arrayWithObject:ca];
            status = set_anchors(trust, (__bridge const void *)anchors);
            LOG("SecTrustSetAnchorCertificates status=%d", status);
            if (status) return 24;
            status = anchors_only(trust, 1);
            LOG("SecTrustSetAnchorCertificatesOnly(true) status=%d", status);
            if (status) return 24;
        }
        LOG("SecTrustEvaluateWithError begin host=%s anchors=%s", [host UTF8String], anchored ? "test-only" : "default");
        void *err = NULL;
        _Bool ok = evaluate(trust, &err);
        NSError *error = (__bridge_transfer NSError *)err;
        LOG("SecTrustEvaluateWithError accepted=%d domain=%s code=%ld", ok,
            [[error domain] UTF8String] ?: "(none)", [error code]);
        if (ok && public_chain) {
            _Bool x1 = public_chain_ends_at_x1(trust);
            LOG("evaluated terminal ISRG Root X1=%d", x1);
            return !wrong && !expired && !incomplete && x1 ? 0 : 23;
        }
        if (ok) return anchored && !wrong ? 0 : 23;
        return 25;  /* Inspect the actual CFError. A service error is not a policy rejection. */
    }
}

static int session_error(NSError *error, _Bool https) {
    LOG("urlsession FAIL domain=%s code=%ld", [[error domain] UTF8String], [error code]);
    int result = https ? https_error(error) : 13;
    for (unsigned depth = 0; error && depth < 4; depth++) {
        if (depth) LOG("underlying[%u] domain=%s code=%ld", depth, [[error domain] UTF8String], [error code]);
        NSDictionary *info = [error userInfo];
        log_error_detail(info, @"NSErrorFailingURLStringKey");
        log_error_detail(info, @"_kCFStreamErrorDomainKey");
        log_error_detail(info, @"_kCFStreamErrorCodeKey");
        log_error_detail(info, @"_NSURLErrorNWPathKey");
        log_error_detail(info, @"_NSURLErrorNWResolutionReportKey");
        id next = [info objectForKey:@"NSUnderlyingError"];
        if (next == error || ![next isKindOfClass:[NSError class]]) break;
        error = next;
    }
    return result;
}

static int check_response(NSData *data, NSURLResponse *response, NSError *error, _Bool https,
                          _Bool expect_body, _Bool public_get) {
    if (error) return session_error(error, https);
    if (![response isKindOfClass:[NSHTTPURLResponse class]]) {
        LOG("http FAIL no HTTP response");
        return 14;
    }
    long status = [(NSHTTPURLResponse *)response statusCode];
    LOG("http status=%ld path=%s", status, public_get ? "/todos/1" : FIXTURE_PATH);
    if (status != 200) return 14;
    if (public_get) {
        static const char expected[] = "{\n  \"userId\": 1,\n  \"id\": 1,\n  \"title\": \"delectus aut autem\",\n  \"completed\": false\n}";
        if ([data length] != sizeof(expected) - 1 || __builtin_memcmp([data bytes], expected, sizeof(expected) - 1)) {
            LOG("public JSON body mismatch (%lu bytes)", [data length]);
            return 15;
        }
        LOG("public HTTPS body OK (%lu exact bytes)", [data length]);
        return 0;
    }
    int result = check_json(data);
    if (https && !expect_body && result == 0) {
        LOG("https body verified; unexpected acceptance of private-CA fixture");
        return 23;
    }
    return result;
}

/* This one-shot process keeps the completion state valid even on timeout. */
static dispatch_semaphore_t finished;
static int response_code;

struct timebase { uint32_t numer, denom; };
int mach_timebase_info(struct timebase *info);
uint64_t mach_absolute_time(void);
static uint64_t large_start;

/* A completion-handler data task buffers the entire response, even if a server
 * ignores the requested size/encoding. Receive this fixed asset in bounded chunks. */
@interface LargeBodyDelegate : LoopbackDelegate <NSURLSessionDataDelegate> {
    NSMutableData *_body;
    _Bool _sawResponse;
}
@end
@implementation LargeBodyDelegate
- (void)URLSession:(NSURLSession *)session dataTask:(NSURLSessionDataTask *)task didReceiveResponse:(NSURLResponse *)response
        completionHandler:(void (^)(long))disposition {
    NSHTTPURLResponse *http = [response isKindOfClass:[NSHTTPURLResponse class]] ? (NSHTTPURLResponse *)response : nil;
    NSString *encoding = [http valueForHTTPHeaderField:@"Content-Encoding"];
    long long length = [response expectedContentLength];
    LOG("http status=%ld path=" LARGE_PATH " encoding=%s length=%lld", [http statusCode],
        [encoding UTF8String] ?: "(absent)", length);
    _Bool identity = !encoding || [encoding caseInsensitiveCompare:@"identity"] == 0;
    _Bool accept = !_sawResponse && [http statusCode] == 200 && identity && (length == -1 || length == (long long)LARGE_BYTES);
    _sawResponse = 1;
    _body = accept ? [NSMutableData dataWithCapacity:LARGE_BYTES] : nil;
    disposition(_body ? 1 : 0);  /* NSURLSessionResponseAllow / NSURLSessionResponseCancel */
}
- (void)URLSession:(NSURLSession *)session dataTask:(NSURLSessionDataTask *)task didReceiveData:(NSData *)chunk {
    if (!_body) return;
    if ([chunk length] > LARGE_BYTES - [_body length]) {
        LOG("large HTTPS FAIL body exceeds %lu bytes", LARGE_BYTES);
        _body = nil;
        [task cancel];
        return;
    }
    [_body appendData:chunk];
}
- (int)verifyBodyAtTick:(uint64_t)end {
    unsigned long bytes = [_body length];
    if (bytes != LARGE_BYTES) {
        LOG("large HTTPS FAIL got %lu of %lu bytes", bytes, LARGE_BYTES);
        return 15;
    }
    uint8_t *(*sha256)(const void *, unsigned, uint8_t *) = dlsym(RTLD_DEFAULT, "CC_SHA256");
    uint8_t digest[32];
    if (!sha256 || !sha256([_body bytes], (unsigned)bytes, digest)) {
        LOG("large HTTPS FAIL SHA-256 unavailable");
        return 11;
    }
    char hex[65];
    for (size_t i = 0; i < sizeof(digest); i++) snprintf(hex + 2*i, 3, "%02x", (unsigned)digest[i]);
    if (strcmp(hex, LARGE_SHA256)) {
        LOG("large HTTPS FAIL sha256=%s", hex);
        return 15;
    }
    struct timebase tb;
    if (end <= large_start || mach_timebase_info(&tb) || !tb.numer || !tb.denom) {
        LOG("large HTTPS FAIL monotonic timebase");
        return 11;
    }
    double seconds = (double)(end - large_start) * tb.numer / tb.denom / NSEC_PER_SEC;
    LOG("large HTTPS OK bytes=%lu sha256=%s elapsed_s=%.6f MiB/s=%.3f scope=resume-to-completion", bytes, hex,
        seconds, bytes / (1024.0 * 1024.0) / seconds);
    return 0;
}
- (void)URLSession:(NSURLSession *)session task:(NSURLSessionTask *)task didCompleteWithError:(NSError *)error {
    uint64_t end = mach_absolute_time();  /* Before hashing and printing. */
    response_code = error ? session_error(error, 1) : [self verifyBodyAtTick:end];
    dispatch_semaphore_signal(finished);
}
@end

/* Throughput benchmark (IOSWINE_NET_FIXTURE_PROBE=urlsession-bench,
 * IOSWINE_NET_BENCH_URL=https://...): one GET, body counted and discarded,
 * time to first byte and MiB/s (Mbit/s) from resume to completion. */
static uint64_t bench_start, bench_first;
static unsigned long long bench_bytes;
static double ticks_s(uint64_t a, uint64_t b) {
    struct timebase tb;
    if (mach_timebase_info(&tb) || !tb.denom) return 0;
    return (double)(b - a) * tb.numer / tb.denom / NSEC_PER_SEC;
}
@interface BenchDelegate : LoopbackDelegate <NSURLSessionDataDelegate>
@end
@implementation BenchDelegate
- (void)URLSession:(NSURLSession *)session dataTask:(NSURLSessionDataTask *)task didReceiveResponse:(NSURLResponse *)response
        completionHandler:(void (^)(long))disposition {
    NSHTTPURLResponse *http = [response isKindOfClass:[NSHTTPURLResponse class]] ? (NSHTTPURLResponse *)response : nil;
    LOG("bench status=%ld length=%lld headers_s=%.3f", [http statusCode], [response expectedContentLength],
        ticks_s(bench_start, mach_absolute_time()));
    disposition([http statusCode] == 200 ? 1 : 0);
}
- (void)URLSession:(NSURLSession *)session dataTask:(NSURLSessionDataTask *)task didReceiveData:(NSData *)chunk {
    if (!bench_first) bench_first = mach_absolute_time();
    bench_bytes += [chunk length];
}
- (void)URLSession:(NSURLSession *)session task:(NSURLSessionTask *)task didCompleteWithError:(NSError *)error {
    uint64_t end = mach_absolute_time();
    double total = ticks_s(bench_start, end), body = bench_first ? ticks_s(bench_first, end) : 0;
    LOG("bench %s bytes=%llu ttfb_s=%.3f total_s=%.3f body_MiB/s=%.2f body_Mbit/s=%.1f overall_Mbit/s=%.1f",
        error ? "FAIL" : "OK", bench_bytes, bench_first ? ticks_s(bench_start, bench_first) : -1.0, total,
        body > 0 ? bench_bytes / 1048576.0 / body : 0, body > 0 ? bench_bytes * 8 / 1e6 / body : 0,
        total > 0 ? bench_bytes * 8 / 1e6 / total : 0);
    if (error) session_error(error, 1);
    response_code = error ? 12 : 0;
    dispatch_semaphore_signal(finished);
}
@end

static int bench_probe(const char *endpoint) {
    NSURL *url = [NSURL URLWithString:[NSString stringWithUTF8String:endpoint]];
    NSURLSessionConfiguration *config = [NSURLSessionConfiguration ephemeralSessionConfiguration];
    finished = dispatch_semaphore_create(0);
    if (!url || !config || !finished) return 11;
    [config setURLCache:nil];
    [config setTimeoutIntervalForRequest:30];
    [config setTimeoutIntervalForResource:120];
    [config setHTTPAdditionalHeaders:[NSDictionary dictionaryWithObject:@"identity" forKey:@"Accept-Encoding"]];
    NSURLSession *session = [NSURLSession sessionWithConfiguration:config delegate:[BenchDelegate new] delegateQueue:nil];
    NSURLSessionDataTask *task = [session dataTaskWithURL:url];
    LOG("bench GET %s", endpoint);
    bench_start = mach_absolute_time();
    [task resume];
    long timed_out = dispatch_semaphore_wait(finished, dispatch_time(DISPATCH_TIME_NOW, 130 * NSEC_PER_SEC));
    if (timed_out) LOG("bench FAIL no completion within 130 s bytes=%llu", bench_bytes);
    [session invalidateAndCancel];
    return timed_out ? 12 : response_code;
}

static int session_probe(const char *endpoint, _Bool https, _Bool expect_body) {
    LOG("urlsession GET %s", endpoint);
    NSURL *url = [NSURL URLWithString:[NSString stringWithUTF8String:endpoint]];
    NSURLSessionConfiguration *config = [NSURLSessionConfiguration ephemeralSessionConfiguration];
    finished = dispatch_semaphore_create(0);
    if (!url || !config || !finished) {
        LOG("urlsession FAIL setup");
        return 11;
    }
    _Bool public_get = !strcmp(endpoint, PUBLIC_URL);
    _Bool large_get = !strcmp(endpoint, LARGE_URL);
    _Bool remote = public_get || large_get;
    int wait_sec = remote ? 50 : 20;
    [config setConnectionProxyDictionary:[NSDictionary dictionary]];
    [config setTimeoutIntervalForRequest:remote ? 20 : 10];
    [config setTimeoutIntervalForResource:remote ? 45 : 15];
    if (large_get) {
        [config setHTTPAdditionalHeaders:[NSDictionary dictionaryWithObject:@"identity" forKey:@"Accept-Encoding"]];
        [config setURLCache:nil];
    }
    LoopbackDelegate *delegate = large_get ? [LargeBodyDelegate new] : [LoopbackDelegate new];
    NSURLSession *session = [NSURLSession sessionWithConfiguration:config delegate:delegate delegateQueue:nil];
    NSURLSessionDataTask *task;
    if (large_get) task = [session dataTaskWithURL:url];
    else {
        task = [session dataTaskWithURL:url completionHandler:^(NSData *data, NSURLResponse *response, NSError *error) {
            response_code = check_response(data, response, error, https, expect_body, public_get);
            dispatch_semaphore_signal(finished);
        }];
    }
    if (!task) {
        LOG("urlsession FAIL creating data task");
        return 11;
    }
    if (large_get) large_start = mach_absolute_time();
    [task resume];
    long timed_out = dispatch_semaphore_wait(finished, dispatch_time(DISPATCH_TIME_NOW, (int64_t)wait_sec * NSEC_PER_SEC));
    if (timed_out) LOG("urlsession FAIL no completion within %ds", wait_sec);
    [session invalidateAndCancel];
    return timed_out ? 12 : response_code;
}

int main(void) {
    const char *mode = getenv("IOSWINE_NET_FIXTURE_PROBE");
    if (mode && !strcmp(mode, "urlsession-public")) {
        @autoreleasepool { return session_probe(PUBLIC_URL, 1, 1); }
    }
    if (mode && !strcmp(mode, "urlsession-bench")) {
        const char *u = getenv("IOSWINE_NET_BENCH_URL");
        if (!u) { LOG("set IOSWINE_NET_BENCH_URL"); return 2; }
        @autoreleasepool { return bench_probe(u); }
    }
    if (mode && !strcmp(mode, "urlsession-large")) {
        @autoreleasepool { return session_probe(LARGE_URL, 1, 1); }
    }
    if (mode && (!strcmp(mode, "trust-default") || !strcmp(mode, "trust-ca") || !strcmp(mode, "trust-wrong-name") ||
                 !strcmp(mode, "trust-public") || !strcmp(mode, "trust-public-wrong-name") ||
                 !strcmp(mode, "trust-public-expired") || !strcmp(mode, "trust-public-incomplete")))
        return trust_probe(mode);
    const char *endpoint = getenv("IOSWINE_NET_FIXTURE_URL");
    _Bool https = 0, named = 0;
    int port = endpoint_port(endpoint, &https, &named);
    if (!port) {
        LOG("set IOSWINE_NET_FIXTURE_URL=http[s]://127.0.0.1:PORT" FIXTURE_PATH " or https://localhost:PORT" FIXTURE_PATH);
        return 2;
    }
    /* This selects the expected outcome only. No trust anchor or credential
     * is handed to Foundation in either arm. */
    _Bool expect_body = named && mode && !strcmp(mode, "urlsession-trusted");
    if (!expect_body && mode && strcmp(mode, "urlsession")) {
        if (!https) return control_probe(mode, port);
        LOG("HTTPS requires urlsession, or urlsession-trusted for localhost");
        return 2;
    }
    struct sockaddr_in peer = {
        .sin_len = sizeof(peer), .sin_family = AF_INET,
        .sin_port = __builtin_bswap16((uint16_t)port),
        .sin_addr.s_addr = __builtin_bswap32(0x7f000001u),
    };
    int tcp = tcp_probe(&peer);
    @autoreleasepool {
        int session = session_probe(endpoint, https, expect_body);
        if (https) LOG("https result tcp=%d urlsession=%d", tcp, session);
        else LOG("%s tcp=%d urlsession=%d", (tcp || session) ? "FAIL" : "PASS", tcp, session);
        return session ? session : tcp;
    }
}
