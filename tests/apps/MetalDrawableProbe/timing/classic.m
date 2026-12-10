/* Public UIKit guest workload. The app never reads a drawable or draws a blur.
 * Old SDK linkage + explicit classic appearance on the supplied iOS 26 cache. */
#import "../../TapLamp/UIKitAPI.h"
typedef struct { double x, y, w, h; } Rect; /* CGRect arm64 HFA */
@interface UIView (Layout)
@property(nonatomic) Rect frame;
@property(nonatomic, readonly) Rect bounds;
- (void)addSubview:(UIView *)view;
@end
@interface UIColor (RGB)
+ (instancetype)colorWithRed:(double)red green:(double)green blue:(double)blue alpha:(double)alpha;
@end
@interface UIFont : NSObject
+ (instancetype)boldSystemFontOfSize:(double)points;
@end
@interface UILabel : UIView
@property(nonatomic, copy) NSString *text;
@property(nonatomic) long textAlignment;
@property(nonatomic, strong) UIFont *font;
@property(nonatomic, strong) UIColor *textColor;
@end
@interface UIBlurEffect : NSObject
+ (instancetype)effectWithStyle:(long)style;
@end
@interface UIToolbarAppearance : NSObject
- (void)configureWithTransparentBackground;
@property(nonatomic, strong) UIBlurEffect *backgroundEffect;
@end
@interface UIToolbar : UIView
@property(nonatomic, copy) UIToolbarAppearance *standardAppearance, *scrollEdgeAppearance;
@end
@interface NSRunLoop : NSObject
+ (instancetype)mainRunLoop;
@end
extern NSString *const NSRunLoopCommonModes;
@interface CADisplayLink : NSObject
+ (instancetype)displayLinkWithTarget:(id)target selector:(SEL)sel;
@property(nonatomic) long preferredFramesPerSecond;
- (void)addToRunLoop:(NSRunLoop *)loop forMode:(NSString *)mode;
- (void)invalidate;
@end
@interface UIViewController (Appearance)
- (void)viewDidAppear:(BOOL)animated;
- (void)viewDidDisappear:(BOOL)animated;
@end
extern int printf(const char *, ...), fflush(void *), strcmp(const char *, const char *);
extern char *getenv(const char *);
static const char *run;

@interface ClassicController : UIViewController {
    UIView *stripes[10], *bits[20];
    UILabel *glyph;
    UIToolbar *bar;
    CADisplayLink *link;
    unsigned seq;
}
@end
@implementation ClassicController
- (void)loadView {
    self.view = [UIView new];
    for (unsigned i = 0; i < 10; ++i) {
        stripes[i] = [UIView new];
        stripes[i].backgroundColor = i % 2 ? [UIColor colorWithRed:.04 green:.20 blue:.96 alpha:1] :
                                             [UIColor colorWithRed:.96 green:.20 blue:.04 alpha:1];
        [self.view addSubview:stripes[i]];
    }
    bar = [UIToolbar new];
    UIToolbarAppearance *appearance = [UIToolbarAppearance new];
    [appearance configureWithTransparentBackground];
    appearance.backgroundEffect = [UIBlurEffect effectWithStyle:1]; /* UIBlurEffectStyleLight */
    bar.standardAppearance = appearance;
    bar.scrollEdgeAppearance = appearance;
    [self.view addSubview:bar];
    glyph = [UILabel new];
    glyph.text = @"E";
    glyph.textAlignment = 1; /* center */
    glyph.textColor = [UIColor blackColor];
    glyph.backgroundColor = [UIColor whiteColor];
    [bar addSubview:glyph];
    for (unsigned i = 0; i < 20; ++i) {
        bits[i] = [UIView new];
        [self.view addSubview:bits[i]];
    }
}
- (void)tick:(CADisplayLink *)sender {
    (void)sender;
    if (seq >= 65535) { [link invalidate]; return; }
    Rect b = self.view.bounds;
    if (!(b.w > 0 && b.h > b.w)) return;
    ++seq;
    double unit = b.w / 8.0, phase = (seq % 64) / 32.0;
    for (unsigned i = 0; i < 10; ++i)
        stripes[i].frame = (Rect){(i - 2.0 + phase) * unit, 0, unit + .25, b.h};
    if (bar.frame.w != b.w || bar.frame.h != .10 * b.h) {
        bar.frame = (Rect){0, .45 * b.h, b.w, .10 * b.h};
        glyph.frame = (Rect){.44 * b.w, .012 * b.h, .12 * b.w, .07 * b.h};
        glyph.font = [UIFont boldSystemFontOfSize:.043 * b.h];
    }
    for (unsigned i = 0; i < 20; ++i) {
        // Black/white sync cells 10, 16 content bits MSB first, trailer 01.
        BOOL black = i == 0 || i == 19 || (i >= 2 && i < 18 && ((seq >> (17 - i)) & 1));
        bits[i].frame = (Rect){(.1 + .04 * i) * b.w, .72 * b.h, .04 * b.w + .25, .045 * b.h};
        bits[i].backgroundColor = black ? [UIColor blackColor] : [UIColor whiteColor];
    }
    printf("IWSCENE/%s/%u/%u\n", run, seq, seq);
    fflush(0);
}
- (void)viewDidAppear:(BOOL)animated {
    [super viewDidAppear:animated];
    if (!link) {
        link = [CADisplayLink displayLinkWithTarget:self selector:@selector(tick:)];
        link.preferredFramesPerSecond = 60;
        [link addToRunLoop:[NSRunLoop mainRunLoop] forMode:NSRunLoopCommonModes];
    }
}
- (void)viewDidDisappear:(BOOL)animated {
    [super viewDidDisappear:animated];
    [link invalidate];
    link = nil;
}
@end
@interface ClassicAppDelegate : UIResponder <UIApplicationDelegate> @end
@implementation ClassicAppDelegate @end
@interface ClassicSceneDelegate : UIResponder <UIWindowSceneDelegate>
@property(nonatomic, strong) UIWindow *window;
@end
@implementation ClassicSceneDelegate
- (void)scene:(UIScene *)scene willConnectToSession:(UISceneSession *)session options:(UISceneConnectionOptions *)options {
    (void)session; (void)options;
    self.window = [[UIWindow alloc] initWithWindowScene:(UIWindowScene *)scene];
    self.window.rootViewController = [ClassicController new];
    [self.window makeKeyAndVisible];
}
@end

static BOOL flag(const char *list, const char *name) {
    for (const char *p = list; p && *p;) {
        const char *q = p, *n = name;
        while (*n && *n == *q) { ++n; ++q; }
        if (!*n && (!*q || *q == ':')) return 1;
        while (*p && *p != ':') ++p;
        if (*p) ++p;
    }
    return 0;
}
int main(int argc, char **argv) {
    @autoreleasepool {
        run = getenv("IOSWINE_TIMING_RUN");
        const char *glass = getenv("IOSWINE_LIQUID_GLASS");
        if (!run || !*run || strcmp(getenv("IOSWINE_SNAPSHOT") ?: "", "0") ||
            strcmp(getenv("IOSWINE_CARENDER") ?: "", "0") || (glass && strcmp(glass, "0")) ||
            !flag(getenv("FEATUREFLAGS_DISABLED"), "SwiftUI/Solarium") ||
            flag(getenv("FEATUREFLAGS_ENABLED"), "SwiftUI/Solarium")) {
            printf("ClassicToolbarProbe: STOP require classic appearance, CPU fallbacks off and run ID\n");
            return 2;
        }
        printf("IWCLASSIC/%s/toolbar/solarium-off/snapshot-off/carender-off\n", run);
        fflush(0);
        return UIApplicationMain(argc, argv, nil, @"ClassicAppDelegate");
    }
}
