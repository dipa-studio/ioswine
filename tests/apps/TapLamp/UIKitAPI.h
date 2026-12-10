/* Public arm64 iOS declarations used by the fixtures when building without an SDK. */
#define nil ((id)0)
typedef _Bool BOOL;
#define NO ((BOOL)0)
typedef unsigned long NSUInteger;
enum {
    UIButtonTypeCustom = 0,
    UIControlStateNormal = 0,
    UIControlStateSelected = 1UL << 2,
    UIControlEventTouchUpInside = 1UL << 6
};

typedef enum : long {
    UIAlertControllerStyleActionSheet = 0,
    UIAlertControllerStyleAlert = 1
} UIAlertControllerStyle;
typedef enum : long {
    UIAlertActionStyleDefault = 0,
    UIAlertActionStyleCancel = 1
} UIAlertActionStyle;

@class NSString, UIScene, UISceneSession, UISceneConnectionOptions, UIWindowScene;

__attribute__((objc_root_class))
@interface NSObject {
    Class isa;
}
+ (instancetype)alloc;
+ (instancetype)new;
@end

@protocol UIApplicationDelegate
@end

@protocol UISceneDelegate
@optional
- (void)scene:(UIScene *)scene willConnectToSession:(UISceneSession *)session
      options:(UISceneConnectionOptions *)options;
@end

@protocol UIWindowSceneDelegate <UISceneDelegate>
@end

@interface UIResponder : NSObject
@end

@interface UIColor : NSObject
+ (UIColor *)blueColor;
+ (UIColor *)greenColor;
+ (UIColor *)yellowColor;
+ (UIColor *)whiteColor;
+ (UIColor *)blackColor;
@end

@interface UIView : UIResponder
@property(nonatomic, strong) UIColor *backgroundColor;
@end

typedef enum : long { UILayoutConstraintAxisVertical = 1 } UILayoutConstraintAxis;
typedef enum : long { UIStackViewDistributionFillEqually = 1 } UIStackViewDistribution;

@interface UIStackView : UIView
@property(nonatomic) UILayoutConstraintAxis axis;
@property(nonatomic) UIStackViewDistribution distribution;
- (void)addArrangedSubview:(UIView *)view;
@end

@interface UIControl : UIView
@property(nonatomic, getter=isSelected) BOOL selected;
- (void)addTarget:(id)target action:(SEL)action forControlEvents:(NSUInteger)events;
@end

@interface UIButton : UIControl
+ (instancetype)buttonWithType:(long)type;
- (void)setTitle:(NSString *)title forState:(NSUInteger)state;
- (void)setTitleColor:(UIColor *)color forState:(NSUInteger)state;
@end

@interface UIPresentationController : NSObject
@end

@interface UIPopoverPresentationController : UIPresentationController
@property(nonatomic, strong) UIView *sourceView;
@end

@interface UIViewController : UIResponder
@property(nonatomic, strong) UIView *view;
@property(nonatomic, readonly) UIPopoverPresentationController *popoverPresentationController;
- (void)loadView;
- (void)presentViewController:(UIViewController *)controller animated:(BOOL)animated
                   completion:(void (^)(void))completion;
@end

@interface UIAlertAction : NSObject
@property(nonatomic, readonly) UIAlertActionStyle style;
+ (instancetype)actionWithTitle:(NSString *)title style:(UIAlertActionStyle)style
                       handler:(void (^)(UIAlertAction *action))handler;
@end

@interface UIAlertController : UIViewController
+ (instancetype)alertControllerWithTitle:(NSString *)title message:(NSString *)message
                          preferredStyle:(UIAlertControllerStyle)style;
- (void)addAction:(UIAlertAction *)action;
@end

@interface UIWindow : UIView
- (instancetype)initWithWindowScene:(UIWindowScene *)scene;
@property(nonatomic, strong) UIViewController *rootViewController;
- (void)makeKeyAndVisible;
@end

extern int UIApplicationMain(int argc, char **argv, NSString *principalClassName, NSString *delegateClassName);
