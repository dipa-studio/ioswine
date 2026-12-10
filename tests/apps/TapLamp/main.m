#if __has_include(<UIKit/UIKit.h>)
#import <UIKit/UIKit.h>
#include <stdio.h>
#else
#import "UIKitAPI.h"
struct __sFILE;
extern int puts(const char *);
extern int fflush(struct __sFILE *);
#endif

@interface LampAppDelegate : UIResponder <UIApplicationDelegate>
@end

@implementation LampAppDelegate
@end

@interface LampSceneDelegate : UIResponder <UIWindowSceneDelegate>
@property(nonatomic, strong) UIWindow *window;
@end

@implementation LampSceneDelegate

- (void)scene:(UIScene *)scene willConnectToSession:(UISceneSession *)session
      options:(UISceneConnectionOptions *)options {
    UIButton *lamp = [UIButton buttonWithType:UIButtonTypeCustom];
    lamp.backgroundColor = [UIColor blueColor];
    [lamp setTitle:@"Lamp OFF - tap to turn on" forState:UIControlStateNormal];
    [lamp setTitleColor:[UIColor whiteColor] forState:UIControlStateNormal];
    [lamp setTitle:@"Lamp ON - tap to turn off" forState:UIControlStateSelected];
    [lamp setTitleColor:[UIColor blackColor] forState:UIControlStateSelected];
    [lamp addTarget:self action:@selector(toggleLamp:) forControlEvents:UIControlEventTouchUpInside];

    UIViewController *controller = [UIViewController new];
    controller.view = lamp;
    self.window = [[UIWindow alloc] initWithWindowScene:(UIWindowScene *)scene];
    self.window.rootViewController = controller;
    [self.window makeKeyAndVisible];
    puts("TapLamp: scene connected (OFF)");
    fflush(0);
}

- (void)toggleLamp:(UIButton *)lamp {
    lamp.selected = !lamp.selected;
    lamp.backgroundColor = lamp.selected ? [UIColor yellowColor] : [UIColor blueColor];
    puts(lamp.selected ? "TapLamp: touchUpInside -> ON" : "TapLamp: touchUpInside -> OFF");
    fflush(0);
}

@end

int main(int argc, char **argv) {
    @autoreleasepool {
        return UIApplicationMain(argc, argv, nil, @"LampAppDelegate");
    }
}
