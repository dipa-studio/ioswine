#if __has_include(<WebKit/WebKit.h>)
#import <UIKit/UIKit.h>
#import <WebKit/WebKit.h>
#import <QuartzCore/QuartzCore.h>
#include <stdio.h>
#else
#import "UIKitAPI.h"
struct __sFILE;
extern int fflush(struct __sFILE *);
extern int printf(const char *, ...);
typedef struct { struct { double x, y; } origin; struct { double width, height; } size; } CGRect;
@interface NSArray : NSObject
- (NSUInteger)count;
- (id)objectAtIndex:(NSUInteger)index;
@end
@interface CALayer : NSObject
- (id)contents;
- (NSArray *)sublayers;
- (CGRect)bounds;
- (id)delegate;
- (BOOL)isHidden;
- (float)opacity;
@end
@interface UIView (ProbeLayers)
- (CALayer *)layer;
@end
@interface NSObject (ProbeDelay)
- (void)performSelector:(SEL)selector withObject:(id)object afterDelay:(double)delay;
@end
@interface NSString : NSObject
+ (instancetype)stringWithUTF8String:(const char *)s;
- (const char *)UTF8String;
@end
@interface NSNumber : NSObject
+ (NSNumber *)numberWithBool:(BOOL)value;
@end
@interface NSDictionary : NSObject
+ (instancetype)dictionaryWithObjects:(const id [])objects forKeys:(const id [])keys count:(NSUInteger)n;
@end
@interface NSUserDefaults : NSObject
+ (instancetype)standardUserDefaults;
- (void)registerDefaults:(NSDictionary *)defaults;
@end
@interface NSError : NSObject
- (NSString *)domain;
- (long)code;
- (NSString *)localizedDescription;
@end
@class WKNavigation;
@interface NSURL : NSObject
+ (instancetype)URLWithString:(NSString *)string;
+ (instancetype)fileURLWithPath:(NSString *)path;
@end
@interface NSURLRequest : NSObject
+ (instancetype)requestWithURL:(NSURL *)url;
@end
@interface NSURLResponse : NSObject
- (NSURL *)URL;
- (BOOL)respondsToSelector:(SEL)selector;
@end
@interface NSHTTPURLResponse : NSURLResponse
- (long)statusCode;
@end
@interface WKNavigationResponse : NSObject
@property(nonatomic, readonly) NSURLResponse *response;
@end
@protocol WKNavigationDelegate @end
@interface WKWebsiteDataStore : NSObject
+ (instancetype)nonPersistentDataStore;
@end
@interface WKWebViewConfiguration : NSObject
@property(nonatomic, strong) WKWebsiteDataStore *websiteDataStore;
@property(nonatomic, strong) id userContentController;
@end
@interface WKWebView : UIView
- (instancetype)initWithFrame:(CGRect)frame configuration:(WKWebViewConfiguration *)config;
@property(nonatomic, weak) id<WKNavigationDelegate> navigationDelegate;
- (WKNavigation *)loadHTMLString:(NSString *)html baseURL:(NSURL *)url;
- (WKNavigation *)loadRequest:(NSURLRequest *)request;
- (void)evaluateJavaScript:(NSString *)script completionHandler:(void (^)(id, NSError *))handler;
@end
#endif

/* Looked up at run time: the probe's WebKit.tbd stays minimal. */
@interface NSObject (ProbeWebKitExtras)
+ (id)defaultStore;
- (void)compileContentRuleListForIdentifier:(NSString *)identifier encodedContentRuleList:(NSString *)rules
                          completionHandler:(void (^)(id, NSError *))handler;
- (void)lookUpContentRuleListForIdentifier:(NSString *)identifier completionHandler:(void (^)(id, NSError *))handler;
- (void)addContentRuleList:(id)list;
- (instancetype)initWithResourceBaseURL:(NSURL *)url error:(NSError **)error;
@end

extern char *getenv(const char *);
extern int strcmp(const char *, const char *);
extern int strncmp(const char *, const char *, unsigned long);
extern char *strstr(const char *, const char *);
extern void *dlopen(const char *, int), *dlsym(void *, const char *);

static NSString *const kProbeHTML = @"<!doctype html>\n"
    "<html>\n<head>\n  <meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">\n"
    "  <title>INIT</title>\n  <style>\n"
    "    html,body{margin:0;width:100%;height:100%;background:#16a34a;}\n"
    "    #box{position:fixed;left:10%;top:15%;width:80%;height:30%;background:#2563eb;}\n"
    "    body::after{content:'';position:fixed;left:25%;top:60%;width:50%;height:20%;background:#2563eb;}\n"
    "    #blocked{position:fixed;left:0;top:0;width:8px;height:8px;background:#16a34a;}\n"
    "  </style>\n</head>\n<body>\n  <div id=\"box\"></div><div id=\"blocked\"></div>\n  <script>\n"
    "    document.getElementById('box').style.background = '#f59e0b';\n"
    "    document.title = 'WK_READY_42';\n  </script>\n</body>\n</html>";

/* IOSWINE_WEBVIEW_PAGE=captcha|local: an hCaptcha-shaped page. A script
 * inserts an iframe; both documents draw a <canvas>, read a pixel back
 * (getImageData) and the frame reports to the parent with postMessage. The
 * canvas and iframe sit on the offline page's amber and blue regions, so the
 * same pixel gate applies. "captcha" loads it as an HTML string (no network);
 * "local" serves it from two loopback origins (127.0.0.1 and 127.0.0.2, the
 * frame and script are cross-site) through the Networking helper. */
#define CAPTCHA_MAIN(SCRIPT) "<!doctype html><html><head>" \
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\"><title>INIT</title><style>" \
    "html,body{margin:0;width:100%;height:100%;background:#16a34a;}" \
    "#c{position:fixed;left:10%;top:15%;width:80%;height:30%;}" \
    "#f{position:fixed;left:25%;top:60%;width:50%;height:20%;border:0;}</style></head><body>" \
    "<canvas id=\"c\" width=\"300\" height=\"200\"></canvas><script>" \
    "var st={px:'none',frame:'wait'};function done(){document.title='WK_CAPTCHA|frame='+st.frame+'|px='+st.px;}" \
    "window.addEventListener('message',function(e){st.frame=e.data==='frame-ok'?'ok':'bad';done();});" \
    "var x=document.getElementById('c').getContext('2d');x.fillStyle='#f59e0b';x.fillRect(0,0,300,200);" \
    "var d=x.getImageData(150,100,1,1).data;st.px=d[0]+','+d[1]+','+d[2];done();</script>" SCRIPT "</body></html>"
#define CAPTCHA_FRAME "<!doctype html><html><head><style>html,body{margin:0;width:100%;height:100%;background:#2563eb;}" \
    "canvas{display:block;width:100%;height:100%;}</style></head><body><canvas id=\"k\" width=\"200\" height=\"100\"></canvas><script>" \
    "var k=document.getElementById('k').getContext('2d');k.fillStyle='#2563eb';k.fillRect(0,0,200,100);" \
    "var p=k.getImageData(100,50,1,1).data;parent.postMessage(p[2]===235?'frame-ok':'frame-bad','*');</script></body></html>"
#define CAPTCHA_API(SRC) "(function(){var f=document.createElement('iframe');f.id='f';" SRC "document.body.appendChild(f);})();"
static const char kCaptchaInline[] = CAPTCHA_MAIN("<script>" CAPTCHA_API("f.srcdoc=" "\"" "<!doctype html><html><head><style>html,body{margin:0;width:100%;height:100%;background:#2563eb;}canvas{display:block;width:100%;height:100%;}</style></head><body><canvas id='k' width='200' height='100'></canvas><script>var k=document.getElementById('k').getContext('2d');k.fillStyle='#2563eb';k.fillRect(0,0,200,100);var p=k.getImageData(100,50,1,1).data;parent.postMessage(p[2]===235?'frame-ok':'frame-bad','*');<\\/script></body></html>" "\";") "</script>");
static const char kCaptchaFrame[] = CAPTCHA_FRAME;
static const char *captcha_mode(void) {
    const char *page = getenv("IOSWINE_WEBVIEW_PAGE");
    return page && (!strcmp(page, "captcha") || !strcmp(page, "local")) ? page : 0;
}

extern int socket(int, int, int), bind(int, const void *, unsigned), listen(int, int), accept(int, void *, unsigned *);
extern int getsockname(int, void *, unsigned *), setsockopt(int, int, int, const void *, unsigned), close(int);
extern long read(int, void *, unsigned long), write(int, const void *, unsigned long);
extern unsigned long strlen(const char *);
extern int snprintf(char *, unsigned long, const char *, ...);
extern int pthread_create(void **, const void *, void *(*)(void *), void *);
struct probe_sin { unsigned char len, family; unsigned short port; unsigned addr; char zero[8]; };
static unsigned short serverPort[2]; /* [0] 127.0.0.1 page, [1] 127.0.0.2 script + frame */
static char pageBody[4096], apiBody[512];

static void respond(int fd, const char *type, const char *body) {
    char head[160];
    int n = snprintf(head, sizeof(head), "HTTP/1.1 %s\r\nContent-Type: %s\r\nContent-Length: %lu\r\n"
                     "Cache-Control: no-store\r\nConnection: close\r\n\r\n",
                     body ? "200 OK" : "404 Not Found", type, body ? strlen(body) : 0ul);
    write(fd, head, (unsigned long)n);
    if (body) write(fd, body, strlen(body));
}
static void *serve(void *arg) {
    int listener = (int)(long)arg, site = listener >> 16;
    listener &= 0xffff;
    for (;;) {
        int fd = accept(listener, 0, 0);
        if (fd < 0) continue;
        char req[2048];
        unsigned long used = 0;
        long n;
        while (used < sizeof(req) - 1 && (n = read(fd, req + used, sizeof(req) - 1 - used)) > 0) {
            used += (unsigned long)n;
            req[used] = 0;
            if (strstr(req, "\r\n\r\n")) break;
        }
        req[used] = 0;
        const char *path = !strncmp(req, "GET ", 4) ? req + 4 : "";
        int plen = 0;
        while (plen < 40 && path[plen] && path[plen] != ' ' && path[plen] != '\r') ++plen;
        printf("WebViewProbe: served site=%d %.*s\n", site, plen, path); fflush(0);
        if (!site && !strncmp(path, "/ ", 2)) respond(fd, "text/html", pageBody);
        else if (site && !strncmp(path, "/api.js ", 8)) respond(fd, "application/javascript", apiBody);
        else if (site && !strncmp(path, "/frame ", 7)) respond(fd, "text/html", kCaptchaFrame);
        else respond(fd, "text/plain", 0);
        close(fd);
    }
    return 0;
}
static int startServer(int site) {
    int fd = socket(2 /* AF_INET */, 1 /* SOCK_STREAM */, 0), one = 1;
    struct probe_sin sin = { sizeof(sin), 2, 0, site ? 0x0200007fu : 0x0100007fu, {0} };
    unsigned len = sizeof(sin);
    if (fd < 0) return 0;
    setsockopt(fd, 0xffff /* SOL_SOCKET */, 4 /* SO_REUSEADDR */, &one, sizeof(one));
    if (bind(fd, &sin, sizeof(sin)) || listen(fd, 16) || getsockname(fd, &sin, &len)) { close(fd); return 0; }
    serverPort[site] = (unsigned short)((sin.port >> 8) | (sin.port << 8));
    void *thread;
    return !pthread_create(&thread, 0, serve, (void *)(long)(fd | site << 16));
}
static NSURL *startLocalSite(void) {
    if (!startServer(0) || !startServer(1)) { printf("WebViewProbe: local server failed\n"); fflush(0); return nil; }
    char script[96], frame[64];
    snprintf(script, sizeof(script), "<script src=\"http://127.0.0.2:%u/api.js\"></script>", serverPort[1]);
    snprintf(frame, sizeof(frame), "f.src='http://127.0.0.2:%u/frame';", serverPort[1]);
    /* CAPTCHA_MAIN with a cross-site script tag in place of SCRIPT. */
    static const char head[] = CAPTCHA_MAIN("@@");
    const char *cut = strstr(head, "@@");
    snprintf(pageBody, sizeof(pageBody), "%.*s%s%s", (int)(cut - head), head, script, cut + 2);
    snprintf(apiBody, sizeof(apiBody), "(function(){var f=document.createElement('iframe');f.id='f';%s"
             "document.body.appendChild(f);})();", frame);
    char url[48];
    snprintf(url, sizeof(url), "http://127.0.0.1:%u/", serverPort[0]);
    printf("WebViewProbe: local site url=%s frame-port=%u\n", url, serverPort[1]); fflush(0);
    return [NSURL URLWithString:[NSString stringWithUTF8String:url]];
}

static const char *text(NSString *string) { return string ? string.UTF8String : "(null)"; }
typedef const char *(*ProbeClassName)(id);
typedef unsigned long (*ProbeCFTypeID)(void *);
typedef void *(*ProbeUnwrap)(void *);
typedef unsigned (*ProbeU32)(void *);
typedef unsigned long (*ProbeSize)(void *);
typedef int (*ProbeLock)(void *, unsigned, unsigned *);
typedef void *(*ProbeBase)(void *);
static void describeSurfaceContents(id contents) {
    if (!contents) return;
    ProbeCFTypeID getType = (ProbeCFTypeID)dlsym((void *)-2, "CFGetTypeID");
    ProbeCFTypeID surfType = (ProbeCFTypeID)dlsym((void *)-2, "IOSurfaceGetTypeID");
    ProbeCFTypeID caSurfType = (ProbeCFTypeID)dlsym((void *)-2, "CAIOSurfaceGetTypeID");
    ProbeUnwrap unwrap = (ProbeUnwrap)dlsym((void *)-2, "CAIOSurfaceGetIOSurface");
    void (*cfRelease)(void *) = (void (*)(void *))dlsym((void *)-2, "CFRelease");
    if (!getType || !surfType) return;
    unsigned long tid = getType((__bridge void *)contents);
    void *surf = 0;
    int owned = 0;
    if (tid == surfType(0)) {
        surf = (__bridge void *)contents;
    } else if (caSurfType && unwrap && tid == caSurfType(0)) {
        surf = unwrap((__bridge void *)contents);
        owned = surf != 0;
    }
    if (!surf) return;
    ProbeU32 getID = (ProbeU32)dlsym((void *)-2, "IOSurfaceGetID");
    ProbeU32 getFmt = (ProbeU32)dlsym((void *)-2, "IOSurfaceGetPixelFormat");
    ProbeU32 getSeed = (ProbeU32)dlsym((void *)-2, "IOSurfaceGetSeed");
    ProbeSize getW = (ProbeSize)dlsym((void *)-2, "IOSurfaceGetWidth");
    ProbeSize getH = (ProbeSize)dlsym((void *)-2, "IOSurfaceGetHeight");
    ProbeSize getBPR = (ProbeSize)dlsym((void *)-2, "IOSurfaceGetBytesPerRow");
    ProbeLock lockFn = (ProbeLock)dlsym((void *)-2, "IOSurfaceLock");
    ProbeLock unlockFn = (ProbeLock)dlsym((void *)-2, "IOSurfaceUnlock");
    ProbeBase baseFn = (ProbeBase)dlsym((void *)-2, "IOSurfaceGetBaseAddress");
    unsigned sid = getID ? getID(surf) : 0, fmt = getFmt ? getFmt(surf) : 0;
    unsigned seed = getSeed ? getSeed(surf) : 0, lockSeed = 0;
    unsigned long w = getW ? getW(surf) : 0, h = getH ? getH(surf) : 0, bpr = getBPR ? getBPR(surf) : 0;
    unsigned nonzero = 0, center = 0;
    if (lockFn && unlockFn && baseFn && w && h && bpr >= w * 4 && !lockFn(surf, 1 /* ReadOnly */, &lockSeed)) {
        const unsigned char *p = (const unsigned char *)baseFn(surf);
        if (p) {
            const unsigned char *c = p + (h / 2) * bpr + (w / 2) * 4;
            center = ((unsigned)c[0]) | ((unsigned)c[1] << 8) | ((unsigned)c[2] << 16) | ((unsigned)c[3] << 24);
            for (unsigned long y = 0; y < h; y += (h > 64 ? h / 64 : 1))
                for (unsigned long x = 0; x < w; x += (w > 64 ? w / 64 : 1)) {
                    const unsigned char *px = p + y * bpr + x * 4;
                    if (px[0] | px[1] | px[2] | px[3]) ++nonzero;
                }
        }
        unlockFn(surf, 1, 0);
    }
    printf("WebViewProbe: surface id=%u fmt=0x%08x size=%lux%lu bpr=%lu seed=%u lockSeed=%u center=0x%08x nonzero=%u\n",
           sid, fmt, w, h, bpr, seed, lockSeed, center, nonzero);
    if (owned && cfRelease) cfRelease(surf);
}
/* Sample the UI process model tree after the commit has had a main-loop
 * turn. No renderInContext: or forcing display (either would change it). */
static void describeLayer(CALayer *layer, unsigned depth, unsigned *remaining, ProbeClassName name) {
    if (!layer || !*remaining || depth > 32) return;
    --*remaining;
    id contents = layer.contents;
    CGRect bounds = layer.bounds;
    NSArray *children = layer.sublayers;
    id owner = layer.delegate;
    printf("WebViewProbe: layer depth=%u class=%s view=%s hidden=%d opacity=%.2f contents=%s size=%.1fx%.1f children=%lu\n",
           depth, name(layer), owner ? name(owner) : "nil", (int)layer.isHidden, (double)layer.opacity,
           contents ? name(contents) : "nil", bounds.size.width,
           bounds.size.height, (unsigned long)children.count);
    if (contents) describeSurfaceContents(contents);
    for (NSUInteger i = 0; *remaining && i < children.count; i++)
        describeLayer([children objectAtIndex:i], depth + 1, remaining, name);
}
/* IOSWINE_WEBVIEW_URL=https://... selects the live-internet gate; unset keeps
 * the deterministic offline page. */
static const char *live_url(void) {
    const char *url = getenv("IOSWINE_WEBVIEW_URL");
    return url && (!strncmp(url, "https://", 8) || !strncmp(url, "http://", 7)) ? url : 0;
}
static void failure(NSError *error, int provisional) {
    printf("WebViewProbe: didFail provisional=%d domain=%s code=%ld\n", provisional, text(error.domain), (long)error.code);
    fflush(0);
}

static Class probeClass(const char *name) {
    Class (*get)(const char *) = (Class (*)(const char *))dlsym((void *)-2, "objc_getClass");
    return get ? get(name) : nil;
}

/* Crash index #2: WebCore::copyLocalizedString (UI process) dereferences
 * CFBundleGetBundleWithIdentifier("com.apple.WebCore"). Call it directly, then
 * through the WKWebExtension manifest error path that crashed SpeedTest. */
static void probeUILocalizedStrings(void) {
    /* RetainPtr<CFStringRef> is returned indirectly (23G90 0x1a33dbb30 stores
     * through x8). A >16-byte aggregate makes the caller pass x8 the same way. */
    typedef struct { void *value, *unused[3]; } ProbeRetainPtr;
    ProbeRetainPtr (*copy)(void *) = (ProbeRetainPtr (*)(void *))dlsym((void *)-2, "_ZN7WebCore19copyLocalizedStringEPK10__CFString");
    void (*cfRelease)(void *) = (void (*)(void *))dlsym((void *)-2, "CFRelease");
    if (!copy) { printf("WebViewProbe: ui-localized unavailable\n"); fflush(0); return; }
    void *value = copy((__bridge void *)@"Cancel").value;
    printf("WebViewProbe: ui-localized result=%s\n", value ? text((__bridge NSString *)value) : "(null)"); fflush(0);
    if (value && cfRelease) cfRelease(value);
    Class extension = probeClass("WKWebExtension");
    const char *home = getenv("HOME");
    if (!extension || !home) { printf("WebViewProbe: webextension unavailable\n"); fflush(0); return; }
    NSURL *empty = [NSURL fileURLWithPath:[NSString stringWithUTF8String:home]];
    NSError *error = nil;
    id loaded = [[extension alloc] initWithResourceBaseURL:empty error:&error];
    printf("WebViewProbe: webextension loaded=%d err=%s\n", loaded != nil, text(error.localizedDescription)); fflush(0);
}

/* Crash index #8: ContentRuleListStore::lookupContentRuleListFile maps the
 * compiled file and API::createExtension RELEASE_ASSERTs on a null
 * SharedMemory. Compile, look up (the crashing path) and install a rule that
 * hides #blocked before the page loads. */
static NSString *const kProbeRules = @"[{\"trigger\":{\"url-filter\":\".*\"},"
    "\"action\":{\"type\":\"css-display-none\",\"selector\":\"#blocked\"}}]";
static void probeContentRuleList(id controller, void (^done)(void)) {
    id store = [probeClass("WKContentRuleListStore") defaultStore];
    if (!store) { printf("WebViewProbe: rules store unavailable\n"); fflush(0); done(); return; }
    [store compileContentRuleListForIdentifier:@"ioswine-probe" encodedContentRuleList:kProbeRules
                             completionHandler:^(id compiled, NSError *compileError) {
        printf("WebViewProbe: rules compile=%s err=%s\n", compiled ? "ok" : "fail", text(compileError.localizedDescription));
        fflush(0);
        [store lookUpContentRuleListForIdentifier:@"ioswine-probe" completionHandler:^(id list, NSError *lookupError) {
            printf("WebViewProbe: rules lookup=%s err=%s\n", list ? "ok" : "fail", text(lookupError.localizedDescription));
            fflush(0);
            if (list) [controller addContentRuleList:list];
            done();
        }];
    }];
}

@interface WebViewProbePage : UIViewController <WKNavigationDelegate> @end
@implementation WebViewProbePage
- (void)describeCommittedLayers:(id)unused {
    (void)unused;
    ProbeClassName name = (ProbeClassName)dlsym((void *)-2 /* RTLD_DEFAULT */, "object_getClassName");
    unsigned remaining = 128;
    if (name) describeLayer(self.view.layer, 0, &remaining, name);
    fflush(0);
}
- (void)loadView {
    WKWebViewConfiguration *config = [WKWebViewConfiguration new];
    config.websiteDataStore = [WKWebsiteDataStore nonPersistentDataStore];
    WKWebView *webView = [[WKWebView alloc] initWithFrame:(CGRect){0} configuration:config];
    webView.navigationDelegate = self;
    self.view = webView;
    printf("WebViewProbe: created\n"); fflush(0);
    const char *captcha = captcha_mode();
    if (captcha && !strcmp(captcha, "captcha")) {
        [webView loadHTMLString:[NSString stringWithUTF8String:kCaptchaInline] baseURL:nil];
        printf("WebViewProbe: captcha page started (inline)\n"); fflush(0);
        return;
    }
    if (captcha) {
        NSURL *site = startLocalSite();
        if (site) [webView loadRequest:[NSURLRequest requestWithURL:site]];
        return;
    }
    const char *url = live_url();
    NSURL *target = url ? [NSURL URLWithString:[NSString stringWithUTF8String:url]] : nil;
    if (target) {
        [webView loadRequest:[NSURLRequest requestWithURL:target]];
        printf("WebViewProbe: loadRequest started url=%s\n", url); fflush(0);
        return;
    }
    if (url) { printf("WebViewProbe: invalid IOSWINE_WEBVIEW_URL\n"); fflush(0); }
    probeContentRuleList(config.userContentController, ^{
        [webView loadHTMLString:kProbeHTML baseURL:nil];
        printf("WebViewProbe: loadHTMLString started\n"); fflush(0);
    });
}
- (void)webView:(WKWebView *)webView didStartProvisionalNavigation:(WKNavigation *)navigation {
    printf("WebViewProbe: didStartProvisional\n"); fflush(0);
}
- (void)webView:(WKWebView *)webView decidePolicyForNavigationResponse:(WKNavigationResponse *)response
    decisionHandler:(void (^)(long))decisionHandler {
    NSURLResponse *r = response.response;
    long status = [r respondsToSelector:@selector(statusCode)] ? ((NSHTTPURLResponse *)r).statusCode : -1;
    printf("WebViewProbe: response status=%ld\n", status); fflush(0);
    decisionHandler(1 /* WKNavigationResponsePolicyAllow */);
}
- (void)webView:(WKWebView *)webView didCommitNavigation:(WKNavigation *)navigation {
    printf("WebViewProbe: didCommit\n"); fflush(0);
}
- (void)webView:(WKWebView *)webView didFinishNavigation:(WKNavigation *)navigation {
    printf("WebViewProbe: didFinish\n"); fflush(0);
    if (captcha_mode()) {
        [self captchaResult:webView];
        return;
    }
    if (live_url()) {
        [webView evaluateJavaScript:@"document.title + '|' + location.protocol + '//' + location.host + '|' + document.readyState"
                  completionHandler:^(id result, NSError *error) {
            printf("WebViewProbe: live result=%s err=%s\n", text(result), text(error.localizedDescription)); fflush(0);
            [self performSelector:@selector(describeCommittedLayers:) withObject:nil afterDelay:1.0];
        }];
        return;
    }
    [webView evaluateJavaScript:@"document.title + ':' + getComputedStyle(document.getElementById('box')).backgroundColor"
              completionHandler:^(id result, NSError *error) {
        printf("WebViewProbe: eval result=%s err=%s\n", text(result), text(error.localizedDescription)); fflush(0);
        /* The reply follows the first CommitLayerTree: dump now as well, so a
         * late runloop timer cannot hide the committed tree. */
        [self describeCommittedLayers:nil];
        [self performSelector:@selector(describeCommittedLayers:) withObject:nil afterDelay:1.0];
        /* WebContent copyLocalizedString: the required-field validation text. */
        [webView evaluateJavaScript:@"(function(){var i=document.createElement('input');i.required=true;"
                                     "i.style.display='none';document.body.appendChild(i);var m=i.validationMessage;"
                                     "i.remove();return m+'|'+getComputedStyle(document.getElementById('blocked')).display;})()"
                  completionHandler:^(id extra, NSError *extraError) {
            printf("WebViewProbe: extras result=%s err=%s\n", text(extra), text(extraError.localizedDescription)); fflush(0);
            probeUILocalizedStrings();
        }];
    }];
}
/* postMessage from the frame is a separate task: poll the title for up to 10 s. */
- (void)captchaResult:(WKWebView *)webView {
    [webView evaluateJavaScript:@"document.title" completionHandler:^(id result, NSError *error) {
        static int tries;
        const char *title = text(result);
        if (!strncmp(title, "WK_CAPTCHA|frame=wait", 21) && ++tries < 20) {
            [self performSelector:@selector(captchaResult:) withObject:webView afterDelay:0.5];
            return;
        }
        printf("WebViewProbe: captcha result=%s err=%s\n", title, text(error.localizedDescription)); fflush(0);
        [self describeCommittedLayers:nil];
        [self performSelector:@selector(describeCommittedLayers:) withObject:nil afterDelay:1.0];
    }];
}
- (void)webView:(WKWebView *)view didFailProvisionalNavigation:(WKNavigation *)navigation withError:(NSError *)error {
    failure(error, 1);
}
- (void)webView:(WKWebView *)view didFailNavigation:(WKNavigation *)navigation withError:(NSError *)error {
    failure(error, 0);
}
- (void)webViewWebContentProcessDidTerminate:(WKWebView *)webView {
    printf("WebViewProbe: webContentProcessDidTerminate\n"); fflush(0);
}
@end

@interface WebViewProbeApp : UIResponder <UIApplicationDelegate> @end
@implementation WebViewProbeApp @end
@interface WebViewProbeScene : UIResponder <UIWindowSceneDelegate>
@property(nonatomic, strong) UIWindow *window;
@end
@implementation WebViewProbeScene
- (void)scene:(UIScene *)scene willConnectToSession:(UISceneSession *)session options:(UISceneConnectionOptions *)options {
    self.window = [[UIWindow alloc] initWithWindowScene:(UIWindowScene *)scene];
    self.window.rootViewController = [WebViewProbePage new];
    [self.window makeKeyAndVisible];
}
@end

int main(int argc, char **argv) {
    @autoreleasepool {
        const char *helper = getenv("IOSWINE_WEBKIT_HELPER");
        if (helper && !strcmp(helper, "1") && getenv("IOSWINE_WEBKIT_HELPER_BIN") && getenv("IOSWINE_LOADER")) {
            void *plugin = dlopen("/usr/lib/ioswine/webkit_bridge.dylib", 4 /* RTLD_LOCAL */);
            int (*start)(void) = plugin ? (int (*)(void))dlsym(plugin, "ioswine_start_webkit") : 0;
            if (!start || !start()) { printf("WebViewProbe: helper bridge unavailable\n"); fflush(0); return 1; }
        }
        [[NSUserDefaults standardUserDefaults] registerDefaults:@{ @"WebKit2GPUProcessForDOMRendering": @NO }];
        return UIApplicationMain(argc, argv, nil, @"WebViewProbeApp");
    }
}
