#if __has_include(<UIKit/UIKit.h>)
#import <UIKit/UIKit.h>
#import <objc/runtime.h>
#include <stdio.h>
#else
#import "../TapLamp/UIKitAPI.h"
typedef struct { double x, y; } CGPoint;
typedef struct { double width, height; } CGSize;
typedef struct { CGPoint origin; CGSize size; } CGRect;
enum { UIControlEventValueChanged = 1UL << 12 };
@interface UIView (ProbeGeometry)
@property(nonatomic) CGRect frame;
- (void)addSubview:(UIView *)view;
@end
@interface UISwitch : UIControl
@property(nonatomic, getter=isOn) BOOL on;
@end
@interface UISegmentedControl : UIControl
@property(nonatomic) long selectedSegmentIndex;
- (void)insertSegmentWithTitle:(NSString *)title atIndex:(NSUInteger)index animated:(BOOL)animated;
@end
@interface NSArray : NSObject
@property(nonatomic, readonly) NSUInteger count;
- (id)objectAtIndex:(NSUInteger)index;
@end
@interface NSSet : NSObject
- (id)anyObject;
@end
@interface UIGestureRecognizer : NSObject
@property(nonatomic, readonly) long state;
@property(nonatomic, readonly) UIView *view;
@end
@interface UITouch : NSObject
@property(nonatomic, readonly) long phase;
@property(nonatomic, readonly) double timestamp;
@property(nonatomic, readonly) UIView *view;
@property(nonatomic, readonly) NSArray *gestureRecognizers;
@end
@interface UIEvent : NSObject
@property(nonatomic, readonly) NSSet *allTouches;
@end
@interface UIWindow (ProbeInput)
- (void)sendEvent:(UIEvent *)event;
@end
extern const char *object_getClassName(id obj);
extern int printf(const char *, ...);
extern int fflush(void *);
#endif

@interface ProbeWindow : UIWindow
@end
@implementation ProbeWindow
- (void)sendEvent:(UIEvent *)event {
    UITouch *touch = event.allTouches.anyObject;
    if (touch) {
        printf("ControlProbe: phase=%ld time=%.6f view=%s", (long)touch.phase,
               touch.timestamp, object_getClassName(touch.view));
        NSArray *gestures = touch.gestureRecognizers;
        for (NSUInteger i = 0; i < gestures.count; ++i) {
            UIGestureRecognizer *g = [gestures objectAtIndex:i];
            printf(" %s/%s=%ld", object_getClassName(g.view), object_getClassName(g), (long)g.state);
        }
        printf("\n");
        fflush(0);
    }
    [super sendEvent:event];
}
@end

@interface ProbeController : UIViewController
@end
@implementation ProbeController
- (void)loadView {
    UIView *root = [UIView new];
    root.backgroundColor = [UIColor whiteColor];
    UIButton *button = [UIButton buttonWithType:UIButtonTypeCustom];
    button.frame = (CGRect){{32, 128}, {180, 44}};
    button.backgroundColor = [UIColor blueColor];
    [button setTitle:@"Button" forState:UIControlStateNormal];
    [button addTarget:self action:@selector(buttonTapped:) forControlEvents:UIControlEventTouchUpInside];
    [root addSubview:button];
    UISwitch *toggle = [UISwitch new];
    toggle.frame = (CGRect){{277, 238}, {51, 31}};
    [toggle addTarget:self action:@selector(switchChanged:) forControlEvents:UIControlEventValueChanged];
    [root addSubview:toggle];
    UISegmentedControl *segments = [UISegmentedControl new];
    segments.frame = (CGRect){{32, 320}, {220, 40}};
    [segments insertSegmentWithTitle:@"Left" atIndex:0 animated:NO];
    [segments insertSegmentWithTitle:@"Right" atIndex:1 animated:NO];
    segments.selectedSegmentIndex = 0;
    [segments addTarget:self action:@selector(segmentChanged:) forControlEvents:UIControlEventValueChanged];
    [root addSubview:segments];
    self.view = root;
}
- (void)switchChanged:(UISwitch *)toggle {
    self.view.backgroundColor = toggle.isOn ? [UIColor greenColor] : [UIColor whiteColor];
    printf("ControlProbe: switch valueChanged=%d\n", (int)toggle.isOn);
    fflush(0);
}
- (void)buttonTapped:(UIButton *)button {
    [button setTitle:@"Button tapped" forState:UIControlStateNormal];
    printf("ControlProbe: button touchUpInside\n");
    fflush(0);
}
- (void)segmentChanged:(UISegmentedControl *)segments {
    printf("ControlProbe: segment valueChanged=%ld\n", (long)segments.selectedSegmentIndex);
    fflush(0);
}
@end

@interface ProbeAppDelegate : UIResponder <UIApplicationDelegate>
@end
@implementation ProbeAppDelegate
@end
@interface ProbeSceneDelegate : UIResponder <UIWindowSceneDelegate>
@property(nonatomic, strong) UIWindow *window;
@end
@implementation ProbeSceneDelegate
- (void)scene:(UIScene *)scene willConnectToSession:(UISceneSession *)session options:(UISceneConnectionOptions *)options {
    self.window = [[ProbeWindow alloc] initWithWindowScene:(UIWindowScene *)scene];
    self.window.rootViewController = [ProbeController new];
    [self.window makeKeyAndVisible];
}
@end

int main(int argc, char **argv) {
    @autoreleasepool { return UIApplicationMain(argc, argv, nil, @"ProbeAppDelegate"); }
}
