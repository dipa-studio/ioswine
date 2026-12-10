#if __has_include(<AuthenticationServices/AuthenticationServices.h>)
#import <AuthenticationServices/AuthenticationServices.h>
#import <UIKit/UIKit.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#else
#import "UIKitAPI.h"
struct __sFILE;
extern int printf(const char *, ...);
extern int fflush(struct __sFILE *);
extern char *getenv(const char *);
extern unsigned long strlen(const char *);
extern int snprintf(char *, unsigned long, const char *, ...);
/* The guest libSystem stub does not export strstr. */
static const char *probe_strstr(const char *s, const char *k) {
    for (; *s; s++) {
        const char *a = s, *b = k;
        while (*b && *a == *b) { a++; b++; }
        if (!*b) return s;
    }
    return *k ? 0 : s;
}
@interface NSString : NSObject
+ (instancetype)stringWithUTF8String:(const char *)text;
@property(readonly) const char *UTF8String;
@end
@interface NSURL : NSObject
+ (instancetype)URLWithString:(NSString *)text;
@property(readonly) NSString *absoluteString;
@end
@interface NSError : NSObject
@property(readonly) long code;
@property(readonly) NSString *domain;
@end
@class ASWebAuthenticationSession;
@protocol ASWebAuthenticationPresentationContextProviding
- (UIWindow *)presentationAnchorForWebAuthenticationSession:(ASWebAuthenticationSession *)session;
@end
@interface ASWebAuthenticationSession : NSObject
- (instancetype)initWithURL:(NSURL *)url callbackURLScheme:(NSString *)scheme
          completionHandler:(void (^)(NSURL *, NSError *))handler;
@property(nonatomic, weak) id<ASWebAuthenticationPresentationContextProviding> presentationContextProvider;
@property(nonatomic) BOOL prefersEphemeralWebBrowserSession;
- (BOOL)start;
@end
@interface NSObject (AuthProbeDelay)
- (void)performSelector:(SEL)selector withObject:(id)object afterDelay:(double)delay;
@end
@interface UIView (AuthProbeAnchor)
@property(nonatomic, readonly) UIWindow *window;
@end
#endif

@interface AuthProbePage : UIViewController <ASWebAuthenticationPresentationContextProviding>
@property(nonatomic, strong) ASWebAuthenticationSession *session;
@property(nonatomic) int cookieStep;
@property(nonatomic) int cookieFailures;
@end

/* Cookie probe (run-cookie-server.py): 1 shared /login sets the cookie and
 * returns a 2500-byte code, 2 shared /check must see it, 3 ephemeral /check
 * must not. Each step starts from the previous completion handler. */
#define AUTH_PROBE_COOKIE_SCHEME "com.googleusercontent.apps.1062961139910-tjdcpu6g9ocbglsuhqdn3qdlo0d382id"
#define AUTH_PROBE_COOKIE_CODE_LEN 2500ul

static unsigned long auth_probe_param_len(const char *url, const char *key) {
    const char *p = probe_strstr(url, key);
    if (!p) return 0;
    p += strlen(key);
    unsigned long n = 0;
    while (p[n] && p[n] != '&' && p[n] != '#') n++;
    return n;
}

@implementation AuthProbePage
- (UIWindow *)presentationAnchorForWebAuthenticationSession:(ASWebAuthenticationSession *)session {
    return self.view.window;
}

- (void)loadView {
    UIStackView *stack = [UIStackView new];
    stack.axis = UILayoutConstraintAxisVertical;
    stack.distribution = UIStackViewDistributionFillEqually;
    for (int private = 0; private <= 1; private++) {
        UIButton *button = [UIButton buttonWithType:UIButtonTypeCustom];
        button.backgroundColor = private ? [UIColor blackColor] : [UIColor blueColor];
        [button setTitle:private ? @"Ephemeral sign-in" : @"Shared sign-in" forState:UIControlStateNormal];
        [button addTarget:self action:private ? @selector(startEphemeral) : @selector(startShared)
          forControlEvents:UIControlEventTouchUpInside];
        [stack addArrangedSubview:button];
    }
    UIButton *cookie = [UIButton buttonWithType:UIButtonTypeCustom];
    cookie.backgroundColor = [UIColor greenColor];
    [cookie setTitle:@"Cookie probe" forState:UIControlStateNormal];
    [cookie addTarget:self action:@selector(startCookieProbe) forControlEvents:UIControlEventTouchUpInside];
    [stack addArrangedSubview:cookie];
    self.view = stack;
}

- (void)startShared { [self startWithEphemeral:NO]; }
- (void)startEphemeral { [self startWithEphemeral:1]; }

- (void)startWithEphemeral:(BOOL)ephemeral {
    if (self.session) return;
    const char *endpoint = getenv("IOSWINE_AUTH_PROBE_URL");
    NSString *address = endpoint && *endpoint ? [NSString stringWithUTF8String:endpoint]
                                              : @"https://example.invalid/auth";
    ASWebAuthenticationSession *session = [[ASWebAuthenticationSession alloc]
        initWithURL:[NSURL URLWithString:address] callbackURLScheme:@"ioswauth"
        completionHandler:^(NSURL *callbackURL, NSError *error) {
            if (error) printf("AuthSessionProbe: error code=%ld domain=%s\n", (long)error.code, error.domain.UTF8String);
            if (callbackURL) printf("AuthSessionProbe: callback url=%s\n", callbackURL.absoluteString.UTF8String);
            if (!error && !callbackURL) printf("AuthSessionProbe: empty completion\n");
            fflush(0);
            self.session = nil;
        }];
    session.presentationContextProvider = self;
    session.prefersEphemeralWebBrowserSession = ephemeral;
    self.session = session;
    BOOL started = [session start];
    printf("AuthSessionProbe: start mode=%s accepted=%d\n", ephemeral ? "ephemeral" : "shared", started);
    fflush(0);
    if (!started) self.session = nil;
}

- (void)startCookieProbe {
    if (self.session || self.cookieStep) return;
    self.cookieFailures = 0;
    self.cookieStep = 1;
    [self runCookieStep];
}

- (void)runCookieStep {
    int step = self.cookieStep;
    const char *base = getenv("IOSWINE_AUTH_COOKIE_BASE");
    if (!base || !*base) base = "http://127.0.0.1:8765";
    char address[512];
    snprintf(address, sizeof(address), "%s%s", base, step == 1 ? "/login" : step == 2 ? "/check?step=2" : "/check?step=3");
    ASWebAuthenticationSession *session = [[ASWebAuthenticationSession alloc]
        initWithURL:[NSURL URLWithString:[NSString stringWithUTF8String:address]]
        callbackURLScheme:@AUTH_PROBE_COOKIE_SCHEME
        completionHandler:^(NSURL *callbackURL, NSError *error) {
            [self finishCookieStep:step url:callbackURL error:error];
        }];
    session.presentationContextProvider = self;
    session.prefersEphemeralWebBrowserSession = step == 3;
    self.session = session;
    BOOL started = [session start];
    printf("AuthSessionProbe: cookie step=%d start mode=%s url=%s accepted=%d\n", step,
           step == 3 ? "ephemeral" : "shared", address, started);
    fflush(0);
    if (!started) [self finishCookieStep:step url:nil error:nil];
}

- (void)finishCookieStep:(int)step url:(NSURL *)callbackURL error:(NSError *)error {
    self.session = nil;
    const char *url = callbackURL ? callbackURL.absoluteString.UTF8String : (const char *)0;
    int ok = 0;
    if (error) printf("AuthSessionProbe: cookie step=%d error code=%ld domain=%s\n", step,
                      (long)error.code, error.domain.UTF8String);
    if (url) {
        printf("AuthSessionProbe: cookie step=%d callback len=%lu url=%s\n", step, strlen(url), url);
        if (probe_strstr(url, AUTH_PROBE_COOKIE_SCHEME ":/oauth2redirect/google?") != url) ok = 0;
        else if (step == 1)
            ok = probe_strstr(url, "state=step1") && auth_probe_param_len(url, "?code=") == AUTH_PROBE_COOKIE_CODE_LEN;
        else if (step == 2)
            ok = probe_strstr(url, "cookie_memorized=1&user=fixture-user") && probe_strstr(url, "state=step2");
        else
            ok = probe_strstr(url, "cookie_memorized=0") && probe_strstr(url, "state=step3");
    }
    printf("AuthSessionProbe: cookie step=%d %s\n", step, ok ? "PASS" : "FAIL");
    if (!ok) self.cookieFailures++;
    if (step < 3) {
        self.cookieStep = step + 1;
        /* Let SFAuthenticationViewController finish dismissing first. */
        [self performSelector:@selector(runCookieStep) withObject:nil afterDelay:1.0];
    } else {
        self.cookieStep = 0;
        printf("AuthSessionProbe: cookie-probe RESULT=%s failures=%d\n",
               self.cookieFailures ? "FAIL" : "PASS", self.cookieFailures);
    }
    fflush(0);
}
@end

@interface AuthProbeApp : UIResponder <UIApplicationDelegate>
@end
@implementation AuthProbeApp
@end
@interface AuthProbeScene : UIResponder <UIWindowSceneDelegate>
@property(nonatomic, strong) UIWindow *window;
@end
@implementation AuthProbeScene
- (void)scene:(UIScene *)scene willConnectToSession:(UISceneSession *)session options:(UISceneConnectionOptions *)options {
    self.window = [[UIWindow alloc] initWithWindowScene:(UIWindowScene *)scene];
    self.window.rootViewController = [AuthProbePage new];
    [self.window makeKeyAndVisible];
}
@end
int main(int argc, char **argv) {
    @autoreleasepool { return UIApplicationMain(argc, argv, nil, @"AuthProbeApp"); }
}
