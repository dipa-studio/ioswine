/* ModalProbe: button-triggered animated UIKit modal presentation and dismissal.
 * Top half (blue) presents a page sheet, bottom half (black) a full-screen modal.
 * The presented controller is one orange (sheet) or purple (full screen) button
 * that dismisses it with animation. Each call and completion logs Mach time, so
 * the log shows whether UIKit ran an animated transition (completion about
 * 0.3-0.5 s after the call) independently of what the presenter captured.
 * The presented controller also carries a white card (shadow, rounded clipped
 * inset) that springs from a non-uniform 0.5 x 1 scale while the modal moves:
 * a frame the native scene cannot draw from in-flight values, which must not
 * stop the rest of the transition. */
#import "UIKitAPI.h"
#define YES ((BOOL)1)
struct __sFILE;
extern int puts(const char *);
extern int fflush(struct __sFILE *);
extern int snprintf(char *, unsigned long, const char *, ...);
extern unsigned long long mach_absolute_time(void);
extern int mach_timebase_info(void *);

enum { UIModalPresentationFullScreen = 0, UIModalPresentationPageSheet = 1 };

@interface UIColor (ModalProbe)
+ (UIColor *)orangeColor;
+ (UIColor *)purpleColor;
@end

typedef struct { double a, b, c, d, tx, ty; } ProbeTransform;
typedef struct { double x, y, w, h; } ProbeRect;
typedef struct { double w, h; } ProbeSize;

@interface UIView (ModalProbe)
+ (BOOL)areAnimationsEnabled;
+ (void)animateWithDuration:(double)duration delay:(double)delay options:(unsigned long)options
                 animations:(void (^)(void))animations completion:(void (^)(BOOL))completion;
@property(nonatomic) ProbeTransform transform;
@property(nonatomic) ProbeRect frame;
@property(nonatomic) BOOL clipsToBounds;
@property(nonatomic, readonly) id layer;
- (void)addSubview:(UIView *)view;
@end

@interface UIBlurEffect : NSObject
+ (instancetype)effectWithStyle:(long)style;
@end

@interface UIVisualEffectView : UIView
- (instancetype)initWithEffect:(UIBlurEffect *)effect;
@end

@interface NSObject (ModalProbeLayer)
- (void)performSelector:(SEL)selector withObject:(id)object afterDelay:(double)delay;
- (void)setCornerRadius:(double)radius;
- (void)setShadowOpacity:(float)opacity;
- (void)setShadowRadius:(double)radius;
- (void)setShadowOffset:(ProbeSize)offset;
@end

@interface UIViewController (ModalProbe)
@property(nonatomic) long modalPresentationStyle;
- (void)dismissViewControllerAnimated:(BOOL)animated completion:(void (^)(void))completion;
@end

static double probe_ms(void) {
    static struct { unsigned numer, denom; } tb;
    if (!tb.denom) mach_timebase_info(&tb);
    return (double)mach_absolute_time() * tb.numer / tb.denom / 1e6;
}

static void probe_log(const char *what, double since) {
    char line[160];
    double now = probe_ms();
    snprintf(line, sizeof(line), "ModalProbe: %s t_ms=%.1f dt_ms=%.1f anims=%d", what, now,
             since > 0 ? now - since : 0.0, (int)[UIButton areAnimationsEnabled]);
    puts(line);
    fflush(0);
}

static UIButton *probe_button(NSString *title, UIColor *color, id target, SEL action) {
    UIButton *button = [UIButton buttonWithType:UIButtonTypeCustom];
    button.backgroundColor = color;
    [button setTitle:title forState:UIControlStateNormal];
    [button setTitleColor:[UIColor whiteColor] forState:UIControlStateNormal];
    [button addTarget:target action:action forControlEvents:UIControlEventTouchUpInside];
    return button;
}

@interface ModalChildController : UIViewController
@property(nonatomic) BOOL sheet;
@property(nonatomic, strong) UIButton *card;
- (void)springCard;
@end

@implementation ModalChildController

- (void)loadView {
    UIButton *root = probe_button(self.sheet ? @"Sheet: tap to dismiss" : @"Full screen: tap to dismiss",
                                  self.sheet ? [UIColor orangeColor] : [UIColor purpleColor], self,
                                  @selector(close:));
    UIButton *card = probe_button(@"", [UIColor whiteColor], nil, (SEL)0);
    card.frame = (ProbeRect){40, 60, 300, 160};
    [card.layer setCornerRadius:24];
    [card.layer setShadowOpacity:0.5f];
    [card.layer setShadowRadius:10];
    [card.layer setShadowOffset:(ProbeSize){0, 6}];
    UIButton *inset = probe_button(@"", [UIColor blueColor], nil, (SEL)0);
    inset.frame = (ProbeRect){20, 20, 260, 120};
    inset.clipsToBounds = YES;
    [inset.layer setCornerRadius:16];
    [card addSubview:inset];
    /* A backdrop inside the card: the CPU raster cannot stand in for it. */
    UIVisualEffectView *blur = [[UIVisualEffectView alloc] initWithEffect:[UIBlurEffect effectWithStyle:2]];
    blur.frame = (ProbeRect){200, 30, 60, 60};
    blur.clipsToBounds = YES;
    [blur.layer setCornerRadius:12];
    [inset addSubview:blur];
    [root addSubview:card];
    self.card = card;
    self.view = root;
}

- (void)springCard {
    UIButton *card = self.card;
    card.transform = (ProbeTransform){0.5, 0, 0, 1, 0, 0};
    [UIButton animateWithDuration:1.2 delay:0 options:0 animations:^{
        card.transform = (ProbeTransform){1, 0, 0, 1, 0, 0};
    } completion:nil];
}

- (void)close:(UIButton *)button {
    (void)button;
    BOOL sheet = self.sheet;
    double t0 = probe_ms();
    probe_log(sheet ? "dismiss sheet call" : "dismiss full call", 0);
    [self dismissViewControllerAnimated:YES completion:^{
        probe_log(sheet ? "dismiss sheet done" : "dismiss full done", t0);
    }];
}

@end

@interface ModalRootController : UIViewController
@end

@implementation ModalRootController

- (void)loadView {
    UIStackView *stack = [UIStackView new];
    stack.axis = UILayoutConstraintAxisVertical;
    stack.distribution = UIStackViewDistributionFillEqually;
    [stack addArrangedSubview:probe_button(@"Present sheet", [UIColor blueColor], self, @selector(openSheet:))];
    [stack addArrangedSubview:probe_button(@"Present full screen", [UIColor blackColor], self,
                                           @selector(openFull:))];
    self.view = stack;
}

- (void)present:(BOOL)sheet {
    ModalChildController *child = [ModalChildController new];
    child.sheet = sheet;
    child.modalPresentationStyle = sheet ? UIModalPresentationPageSheet : UIModalPresentationFullScreen;
    double t0 = probe_ms();
    probe_log(sheet ? "present sheet call" : "present full call", 0);
    [self presentViewController:child animated:YES completion:^{
        probe_log(sheet ? "present sheet done" : "present full done", t0);
    }];
    [child performSelector:@selector(springCard) withObject:nil afterDelay:0.0];
}

- (void)openSheet:(UIButton *)button {
    (void)button;
    [self present:YES];
}

- (void)openFull:(UIButton *)button {
    (void)button;
    [self present:NO];
}

@end

@interface ModalAppDelegate : UIResponder <UIApplicationDelegate>
@end

@implementation ModalAppDelegate
@end

@interface ModalSceneDelegate : UIResponder <UIWindowSceneDelegate>
@property(nonatomic, strong) UIWindow *window;
@end

@implementation ModalSceneDelegate

- (void)scene:(UIScene *)scene willConnectToSession:(UISceneSession *)session
      options:(UISceneConnectionOptions *)options {
    self.window = [[UIWindow alloc] initWithWindowScene:(UIWindowScene *)scene];
    self.window.rootViewController = [ModalRootController new];
    [self.window makeKeyAndVisible];
    puts("ModalProbe: scene connected");
    fflush(0);
}

@end

int main(int argc, char **argv) {
    @autoreleasepool {
        return UIApplicationMain(argc, argv, nil, @"ModalAppDelegate");
    }
}
