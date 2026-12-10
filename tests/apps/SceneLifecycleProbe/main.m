#if __has_include(<UIKit/UIKit.h>)
#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#include <stdio.h>
#else
#import "SceneAPI.h"
#endif

/* All entry points below run on UIKit's main thread. Count on entry, before
 * storage or window setup: if either stalls, the delivered callback survives. */
enum ProbeEvent {
    processStart, appDidFinishLaunching, appWillTerminate, willConnect, sceneWillEnterForeground,
    sceneDidBecomeActive, sceneWillResignActive, sceneDidEnterBackground, sceneDidDisconnect, tap,
    stateRestorationActivityForScene, restoreInteractionState, eventCount
};
static unsigned counts[eventCount], sequence;
static int pid;
static NSString *const pages[] = { @"A", @"B", @"C" };
static NSString *const activityType = @"org.ioswine.fixture.scenelifecycleprobe.page";

static int pageIndex(id value) {
    for (int i = 0; i < 3; ++i) {
        if ([pages[i] isEqual:value]) return i;
    }
    return -1;
}

static char pageLabel(int index) {
    return index >= 0 && index < 3 ? (char)('A' + index) : '-';
}

static unsigned recordEvent(enum ProbeEvent event, const char *name, UIScene *scene, int page, const char *op) {
    unsigned seq = ++sequence;
    printf("SceneLifecycleProbe: pid=%d seq=%u event=%s count=%u activation=%ld page=%c op=%s\n",
           pid, seq, name, ++counts[event], scene ? (long)scene.activationState : -9L, pageLabel(page), op);
    fflush(0);
    return seq;
}
#define RECORD(name, scene, page, op) recordEvent(name, #name, scene, page, op)

static void recordResult(unsigned seq, const char *outcome, int page, const char *activity) {
    printf("SceneLifecycleProbe: pid=%d resultFor=%u outcome=%s page=%c activity=%s\n",
           pid, seq, outcome, pageLabel(page), activity);
    fflush(0);
}

static NSString *checkpointPath(void) {
    return [NSHomeDirectory() stringByAppendingPathComponent:@"Documents/SceneLifecycleProbe-page.txt"];
}

@interface ProbeAppDelegate : UIResponder <UIApplicationDelegate>
@end
@implementation ProbeAppDelegate
- (BOOL)application:(UIApplication *)app didFinishLaunchingWithOptions:(NSDictionary *)options {
    RECORD(appDidFinishLaunching, nil, -1, "none");
    return 1;
}
- (void)applicationWillTerminate:(UIApplication *)app {
    RECORD(appWillTerminate, nil, -1, "none");
}
@end

@interface ProbeSceneDelegate : UIResponder <UIWindowSceneDelegate>
@property(nonatomic, strong) UIWindow *window;
@end
@implementation ProbeSceneDelegate {
    UIButton *_button;
    int _page;          /* The app's own checkpoint, restored at connection. */
    int _activityPage;  /* Independently restored only from a real UIKit activity. */
}

- (void)showPage {
    NSString *badge = _activityPage >= 0 ? pages[_activityPage] : @"-";
    NSString *title = [NSString stringWithFormat:@"Page %@  |  UIKit %@  |  Tap", pages[_page], badge];
    [_button setTitle:title forState:UIControlStateNormal];
    switch (_page) {
        case 0: _button.backgroundColor = [UIColor blueColor]; break;
        case 1: _button.backgroundColor = [UIColor greenColor]; break;
        case 2: _button.backgroundColor = [UIColor yellowColor]; break;
    }
    [_button setTitleColor:_page == 0 ? [UIColor whiteColor] : [UIColor blackColor] forState:UIControlStateNormal];
}

- (const char *)applyActivity:(NSUserActivity *)activity {
    if (!activity) return "none";
    if (![activityType isEqualToString:activity.activityType]) return "other-type";
    int restored = pageIndex([activity.userInfo objectForKey:@"page"]);
    if (restored < 0) return "invalid";
    _activityPage = restored;
    return [pages[restored] UTF8String];
}

- (void)scene:(UIScene *)scene willConnectToSession:(UISceneSession *)session options:(UISceneConnectionOptions *)options {
    unsigned seq = RECORD(willConnect, scene, -1, "read-checkpoint+session-activity");
    _page = 0;
    _activityPage = -1;
    NSError *error = nil;
    NSString *saved = [NSString stringWithContentsOfFile:checkpointPath() encoding:NSUTF8StringEncoding error:&error];
    int restored = pageIndex(saved);
    const char *outcome;
    if (restored >= 0) {
        _page = restored;
        outcome = "file-restored";
    } else if (saved) {
        outcome = "file-invalid";
    } else if ([NSCocoaErrorDomain isEqualToString:error.domain] && error.code == NSFileReadNoSuchFileError) {
        outcome = "file-missing";
    } else {
        outcome = "file-read-failed";
    }
    recordResult(seq, outcome, _page, [self applyActivity:session.stateRestorationActivity]);

    _button = [UIButton buttonWithType:UIButtonTypeCustom];
    [_button addTarget:self action:@selector(nextPage:) forControlEvents:UIControlEventTouchUpInside];
    [self showPage];
    UIViewController *root = [UIViewController new];
    root.view = _button;
    self.window = [[UIWindow alloc] initWithWindowScene:(UIWindowScene *)scene];
    self.window.rootViewController = root;
    [self.window makeKeyAndVisible];
}

- (void)nextPage:(UIButton *)sender {
    _page = (_page + 1) % 3;
    RECORD(tap, self.window.windowScene, _page, "edit-memory");
    [self showPage];
}
- (void)sceneWillEnterForeground:(UIScene *)scene { RECORD(sceneWillEnterForeground, scene, _page, "none"); }
- (void)sceneDidBecomeActive:(UIScene *)scene { RECORD(sceneDidBecomeActive, scene, _page, "none"); }
- (void)sceneWillResignActive:(UIScene *)scene { RECORD(sceneWillResignActive, scene, _page, "none"); }
- (void)sceneDidDisconnect:(UIScene *)scene { RECORD(sceneDidDisconnect, scene, _page, "none"); }

- (void)sceneDidEnterBackground:(UIScene *)scene {
    unsigned seq = RECORD(sceneDidEnterBackground, scene, _page, "write-checkpoint");
    BOOL written = [pages[_page] writeToFile:checkpointPath() atomically:1 encoding:NSUTF8StringEncoding error:0];
    recordResult(seq, written ? "file-written" : "file-write-failed", _page, "none");
}

- (NSUserActivity *)stateRestorationActivityForScene:(UIScene *)scene {
    unsigned seq = RECORD(stateRestorationActivityForScene, scene, _page, "offer-activity");
    NSUserActivity *activity = [[NSUserActivity alloc] initWithActivityType:activityType];
    activity.eligibleForHandoff = NO;
    activity.userInfo = [NSDictionary dictionaryWithObject:pages[_page] forKey:@"page"];
    recordResult(seq, activity ? "activity-offered" : "activity-create-failed", _page, "none");
    return activity;
}

- (void)scene:(UIScene *)scene restoreInteractionStateWithUserActivity:(NSUserActivity *)activity {
    unsigned seq = RECORD(restoreInteractionState, scene, _page, "restore-activity");
    recordResult(seq, "activity-delivered", _page, [self applyActivity:activity]);
    [self showPage];
}
@end

int main(int argc, char **argv) {
    @autoreleasepool {
        pid = [NSProcessInfo processInfo].processIdentifier;
        RECORD(processStart, nil, -1, "none");
        return UIApplicationMain(argc, argv, nil, @"ProbeAppDelegate");
    }
}
