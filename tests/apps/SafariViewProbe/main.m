#if __has_include(<SafariServices/SafariServices.h>)
#import <SafariServices/SafariServices.h>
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
extern int strcmp(const char *, const char *);
@interface NSURL : NSObject
+ (instancetype)URLWithString:(NSString *)string;
@end
@protocol SFSafariViewControllerDelegate
@end
@interface SFSafariViewController : UIViewController
- (instancetype)initWithURL:(NSURL *)url;
@property(nonatomic, weak) id<SFSafariViewControllerDelegate> delegate;
@end
@interface UIViewController (SafariProbePresentation)
@property(nonatomic, readonly) UIViewController *presentedViewController;
@end
#endif

@interface SafariProbePage : UIViewController <SFSafariViewControllerDelegate>
@property(nonatomic) unsigned presentations;
@property(nonatomic) unsigned finishes;
@end

@implementation SafariProbePage
- (void)loadView {
    UIButton *open = [UIButton buttonWithType:UIButtonTypeCustom];
    open.backgroundColor = [UIColor blueColor];
    [open setTitle:@"Open guide" forState:UIControlStateNormal];
    [open setTitleColor:[UIColor whiteColor] forState:UIControlStateNormal];
    [open addTarget:self action:@selector(openGuide:) forControlEvents:UIControlEventTouchUpInside];
    self.view = open;
}

- (void)openGuide:(UIButton *)button {
    if (self.presentedViewController) return;
    unsigned attempt = ++self.presentations;
    printf("SafariViewProbe: open %u from presenter, finishes=%u\n", attempt, self.finishes);
    fflush(0);
    const char *guide = getenv("IOSWINE_SAFARI_PROBE_GUIDE");
    NSString *address = guide && !strcmp(guide, "1")
        ? @"https://aidoku.app/help/guides/getting-started/#installing-a-source"
        : @"https://example.invalid/guide/#section";
    NSURL *url = [NSURL URLWithString:address];
    SFSafariViewController *safari = [[SFSafariViewController alloc] initWithURL:url];
    // First presentation matches an app with no Safari delegate. Alternate on reopen.
    if (attempt % 2 == 0) safari.delegate = self;
    [button setTitle:@"Reopen guide" forState:UIControlStateNormal];
    [self presentViewController:safari animated:1 completion:^{
        printf("SafariViewProbe: presented %u\n", attempt);
        fflush(0);
    }];
}

- (void)safariViewControllerDidFinish:(SFSafariViewController *)controller {
    self.finishes++;
    printf("SafariViewProbe: finish %u for presentation %u\n", self.finishes, self.presentations);
    fflush(0);
}

- (void)safariViewController:(SFSafariViewController *)controller didCompleteInitialLoad:(BOOL)loaded {
    printf("SafariViewProbe: initial load %s\n", loaded ? "success" : "failure");
    fflush(0);
}
@end

@interface SafariProbeApp : UIResponder <UIApplicationDelegate>
@end
@implementation SafariProbeApp
@end

@interface SafariProbeScene : UIResponder <UIWindowSceneDelegate>
@property(nonatomic, strong) UIWindow *window;
@end
@implementation SafariProbeScene
- (void)scene:(UIScene *)scene willConnectToSession:(UISceneSession *)session
      options:(UISceneConnectionOptions *)options {
    self.window = [[UIWindow alloc] initWithWindowScene:(UIWindowScene *)scene];
    self.window.rootViewController = [SafariProbePage new];
    [self.window makeKeyAndVisible];
}
@end

int main(int argc, char **argv) {
    @autoreleasepool { return UIApplicationMain(argc, argv, nil, @"SafariProbeApp"); }
}
