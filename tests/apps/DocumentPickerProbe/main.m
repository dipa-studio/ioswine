#if __has_include(<UniformTypeIdentifiers/UniformTypeIdentifiers.h>)
#import <UIKit/UIKit.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#else
#import "../TapLamp/UIKitAPI.h"
@class NSURL, UTType;
extern UTType *const UTTypePlainText;
@interface NSString : NSObject
+ (instancetype)stringWithFormat:(NSString *)format, ...;
@end
@interface NSArray<__covariant ObjectType> : NSObject
+ (instancetype)arrayWithObjects:(const id [])objects count:(NSUInteger)count;
@property(readonly) NSUInteger count;
- (ObjectType)firstObject;
@end
@interface NSURL : NSObject
- (BOOL)isFileURL;
@end
@interface NSData : NSObject
+ (instancetype)dataWithContentsOfURL:(NSURL *)url;
@property(readonly) NSUInteger length;
@property(readonly) const void *bytes;
@end
@protocol UIDocumentPickerDelegate
@end
@interface UIDocumentPickerViewController : UIViewController
- (instancetype)initForOpeningContentTypes:(NSArray<UTType *> *)types asCopy:(BOOL)copy;
@property(nonatomic, weak) id<UIDocumentPickerDelegate> delegate;
@property(nonatomic) BOOL allowsMultipleSelection;
@end
@interface UIViewController (DocumentProbePresentation)
@property(nonatomic, readonly) UIViewController *presentedViewController;
@end
typedef struct { double x, y; } CGPoint;
typedef struct { double width, height; } CGSize;
typedef struct { CGPoint origin; CGSize size; } CGRect;
@interface UIView (DocumentProbeGeometry)
@property(nonatomic, readonly) CGRect bounds;
@property(nonatomic, readonly) UIWindow *window;
- (CGPoint)convertPoint:(CGPoint)point toView:(UIView *)view;
@end
struct __sFILE;
extern int printf(const char *, ...) __attribute__((format(printf, 1, 2)));
extern int fflush(struct __sFILE *);
extern char *getenv(const char *);
extern int strcmp(const char *, const char *);
extern int memcmp(const void *, const void *, __SIZE_TYPE__);
#endif

@interface DocumentProbePage : UIViewController <UIDocumentPickerDelegate>
@property(nonatomic) unsigned presentations, cancellations, selections, taps;
@property(nonatomic, strong) UIDocumentPickerViewController *lastPicker;
@end

@implementation DocumentProbePage
- (UIButton *)button:(NSString *)title action:(SEL)action background:(UIColor *)color {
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
    [stack addArrangedSubview:[self button:@"Files" action:@selector(openFiles) background:[UIColor blueColor]]];
    [stack addArrangedSubview:[self button:@"Presenter taps: 0" action:@selector(tapPresenter:) background:[UIColor blackColor]]];
    [stack addArrangedSubview:[self button:@"Unrelated alert" action:@selector(openAlert) background:[UIColor blueColor]]];
    self.view = stack;
}

- (void)openFiles {
    if (self.presentedViewController) return;
    unsigned attempt = ++self.presentations;
    BOOL asCopy = attempt % 3 != 2;
    BOOL hasDelegate = attempt % 3 != 0;
    printf("DocumentPickerProbe: open=%u asCopy=%d multiple=%d delegate=%d cancels=%u picks=%u\n",
           attempt, asCopy, !asCopy, hasDelegate, self.cancellations, self.selections);
    fflush(0);
    UIDocumentPickerViewController *picker = [[UIDocumentPickerViewController alloc]
        initForOpeningContentTypes:@[UTTypePlainText] asCopy:asCopy];
    printf("DocumentPickerProbe: initialized=%d open=%u\n", picker != nil, attempt);
    fflush(0);
    if (!picker) return;
    self.lastPicker = picker;
    picker.allowsMultipleSelection = !asCopy;
    picker.delegate = hasDelegate ? self : nil;
    [self presentViewController:picker animated:1 completion:^{
        printf("DocumentPickerProbe: presented=%u\n", attempt);
        /* Calibrate the physical tap from the real sheet geometry, even when
         * the fallback is off. The probe never locates or invokes the control. */
        UIView *view = picker.view;
        UIWindow *window = view.window;
        CGRect bounds = view.bounds, screen = window.bounds;
        if (screen.size.width > 0 && screen.size.height > 0) {
            CGPoint middle = {bounds.origin.x + bounds.size.width / 2, bounds.origin.y + bounds.size.height / 2};
            CGPoint point = [view convertPoint:middle toView:window];
            printf("DocumentPickerProbe: sheetCenter=%.6f,%.6f\n", (point.x - screen.origin.x) / screen.size.width,
                   (point.y - screen.origin.y) / screen.size.height);
        }
        fflush(0);
    }];
}

- (void)documentPickerWasCancelled:(UIDocumentPickerViewController *)picker {
    printf("DocumentPickerProbe: cancel=%u open=%u current=%d\n",
           ++self.cancellations, self.presentations, picker == self.lastPicker);
    fflush(0);
}

- (void)documentPicker:(UIDocumentPickerViewController *)picker didPickDocumentsAtURLs:(NSArray<NSURL *> *)urls {
    printf("DocumentPickerProbe: pick=%u open=%u current=%d urls=%lu\n",
           ++self.selections, self.presentations, picker == self.lastPicker, (unsigned long)urls.count);
    const char *verify = getenv("IOSWINE_DOCPICKER_FIXTURE_BYTES");
    if (verify && strcmp(verify, "1") == 0) {
        static const char expected[] = "ioswine picker\0\xff\n";
        NSURL *url = urls.count == 1 ? [urls firstObject] : nil;
        NSData *bytes = [url isFileURL] ? [NSData dataWithContentsOfURL:url] : nil;
        int exact = bytes.length == sizeof(expected) - 1 && memcmp(bytes.bytes, expected, sizeof(expected) - 1) == 0;
        printf("DocumentPickerProbe: copy fileURL=%d bytes=%lu exact=%d\n", [url isFileURL], (unsigned long)bytes.length, exact);
    }
    fflush(0);
}

- (void)documentPicker:(UIDocumentPickerViewController *)picker didPickDocumentAtURL:(NSURL *)url {
    printf("DocumentPickerProbe: pick=%u open=%u current=%d legacyURL=%d\n",
           ++self.selections, self.presentations, picker == self.lastPicker, url != nil);
    fflush(0);
}

- (void)tapPresenter:(UIButton *)button {
    [button setTitle:[NSString stringWithFormat:@"Presenter taps: %u", ++self.taps] forState:UIControlStateNormal];
    printf("DocumentPickerProbe: presenterTap=%u open=%u modal=%d cancels=%u picks=%u\n",
           self.taps, self.presentations, self.presentedViewController != nil, self.cancellations, self.selections);
    fflush(0);
}

- (void)openAlert {
    printf("DocumentPickerProbe: unrelated alert requested\n");
    fflush(0);
    UIAlertController *alert = [UIAlertController alertControllerWithTitle:@"Unrelated alert" message:nil
                                                            preferredStyle:UIAlertControllerStyleAlert];
    [alert addAction:[UIAlertAction actionWithTitle:@"OK" style:UIAlertActionStyleDefault handler:nil]];
    [self presentViewController:alert animated:1 completion:^{
        printf("DocumentPickerProbe: unrelated alert presented\n");
        fflush(0);
    }];
}
@end

@interface DocumentProbeApp : UIResponder <UIApplicationDelegate>
@end
@implementation DocumentProbeApp
@end

@interface DocumentProbeScene : UIResponder <UIWindowSceneDelegate>
@property(nonatomic, strong) UIWindow *window;
@end
@implementation DocumentProbeScene
- (void)scene:(UIScene *)scene willConnectToSession:(UISceneSession *)session
      options:(UISceneConnectionOptions *)options {
    self.window = [[UIWindow alloc] initWithWindowScene:(UIWindowScene *)scene];
    self.window.rootViewController = [DocumentProbePage new];
    [self.window makeKeyAndVisible];
}
@end

int main(int argc, char **argv) {
    @autoreleasepool { return UIApplicationMain(argc, argv, nil, @"DocumentProbeApp"); }
}
