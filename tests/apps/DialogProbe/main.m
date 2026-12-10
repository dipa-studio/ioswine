#if __has_include(<UIKit/UIKit.h>)
#import <UIKit/UIKit.h>
#include <stdio.h>
#else
#import "UIKitAPI.h"
struct __sFILE;
extern int puts(const char *);
extern int fflush(struct __sFILE *);
#endif

@interface DialogViewController : UIViewController
@end

@implementation DialogViewController

- (UIButton *)buttonWithTitle:(NSString *)title color:(UIColor *)color action:(SEL)action {
    UIButton *button = [UIButton buttonWithType:UIButtonTypeCustom];
    button.backgroundColor = color;
    [button setTitle:title forState:UIControlStateNormal];
    [button setTitleColor:[UIColor whiteColor] forState:UIControlStateNormal];
    [button addTarget:self action:action forControlEvents:UIControlEventTouchUpInside];
    return button;
}

- (void)loadView {
    UIStackView *stack = [UIStackView new];
    stack.axis = UILayoutConstraintAxisVertical;
    stack.distribution = UIStackViewDistributionFillEqually;
    [stack addArrangedSubview:[self buttonWithTitle:@"Open alert" color:[UIColor blueColor]
                                             action:@selector(openAlert:)]];
    [stack addArrangedSubview:[self buttonWithTitle:@"Open action sheet" color:[UIColor blackColor]
                                             action:@selector(openSheet:)]];
    self.view = stack;
}

- (void)openAlert:(UIButton *)button {
    [self presentDialog:UIAlertControllerStyleAlert fromButton:button];
}

- (void)openSheet:(UIButton *)button {
    [self presentDialog:UIAlertControllerStyleActionSheet fromButton:button];
}

- (void)presentDialog:(UIAlertControllerStyle)style fromButton:(UIButton *)button {
    BOOL isAlert = style == UIAlertControllerStyleAlert;
    UIAlertController *dialog = [UIAlertController alertControllerWithTitle:isAlert ? @"Alert probe" : @"Sheet probe"
                                                                    message:nil preferredStyle:style];
    void (^recordChoice)(UIAlertAction *) = ^(UIAlertAction *action) {
        [button setTitleColor:[UIColor blackColor] forState:UIControlStateNormal];
        if (action.style == UIAlertActionStyleCancel) {
            button.backgroundColor = [UIColor yellowColor];
            [button setTitle:isAlert ? @"Alert: cancelled" : @"Sheet: cancelled" forState:UIControlStateNormal];
            puts(isAlert ? "DialogProbe: alert -> Cancel" : "DialogProbe: sheet -> Cancel");
        } else {
            button.backgroundColor = [UIColor greenColor];
            [button setTitle:isAlert ? @"Alert: applied" : @"Sheet: applied" forState:UIControlStateNormal];
            puts(isAlert ? "DialogProbe: alert -> Apply" : "DialogProbe: sheet -> Apply");
        }
        fflush(0);
    };
    [dialog addAction:[UIAlertAction actionWithTitle:@"Apply" style:UIAlertActionStyleDefault handler:recordChoice]];
    [dialog addAction:[UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel handler:recordChoice]];
    if (!isAlert) {
        dialog.popoverPresentationController.sourceView = button;
    }
    [self presentViewController:dialog animated:NO completion:^{
        puts(isAlert ? "DialogProbe: alert presented" : "DialogProbe: sheet presented");
        fflush(0);
    }];
}

@end

@interface DialogAppDelegate : UIResponder <UIApplicationDelegate>
@end

@implementation DialogAppDelegate
@end

@interface DialogSceneDelegate : UIResponder <UIWindowSceneDelegate>
@property(nonatomic, strong) UIWindow *window;
@end

@implementation DialogSceneDelegate

- (void)scene:(UIScene *)scene willConnectToSession:(UISceneSession *)session
      options:(UISceneConnectionOptions *)options {
    self.window = [[UIWindow alloc] initWithWindowScene:(UIWindowScene *)scene];
    self.window.rootViewController = [DialogViewController new];
    [self.window makeKeyAndVisible];
}

@end

int main(int argc, char **argv) {
    @autoreleasepool {
        return UIApplicationMain(argc, argv, nil, @"DialogAppDelegate");
    }
}
