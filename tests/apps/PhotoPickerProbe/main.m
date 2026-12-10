#if __has_include(<PhotosUI/PhotosUI.h>)
#import <PhotosUI/PhotosUI.h>
#import <UIKit/UIKit.h>
#include <stdio.h>
#include <string.h>
#else
#import "../TapLamp/UIKitAPI.h"
extern int printf(const char *, ...) __attribute__((format(printf, 1, 2)));
struct __sFILE;
extern int fflush(struct __sFILE *);
extern int memcmp(const void *, const void *, __SIZE_TYPE__);
@interface NSString : NSObject
- (BOOL)isEqualToString:(NSString *)other;
@end
@interface NSArray<__covariant ObjectType> : NSObject
+ (instancetype)arrayWithObject:(ObjectType)obj;
@property(readonly) NSUInteger count;
@property(readonly) ObjectType firstObject;
- (BOOL)containsObject:(ObjectType)obj;
@end
@interface NSDictionary : NSObject
- (id)objectForKeyedSubscript:(id)key;
@end
@interface NSURL : NSObject
- (BOOL)isFileURL;
@end
@interface NSData : NSObject
+ (instancetype)dataWithContentsOfURL:(NSURL *)url;
@property(readonly) NSUInteger length;
@property(readonly) const void *bytes;
@end
@interface UIViewController (PhotoProbePresentation)
@property(nonatomic, readonly) UIViewController *presentedViewController;
- (void)dismissViewControllerAnimated:(BOOL)animated completion:(void (^)(void))completion;
@end
typedef struct { double width, height; } CGSize;
@interface UIImage : NSObject
@property(readonly) CGSize size;
@end
@protocol UINavigationControllerDelegate @end
@protocol UIImagePickerControllerDelegate @end
enum { UIImagePickerControllerSourceTypePhotoLibrary = 0 };
extern NSString *const UIImagePickerControllerMediaType, *const UIImagePickerControllerImageURL,
                *const UIImagePickerControllerOriginalImage;
@interface UIImagePickerController : UIViewController
+ (BOOL)isSourceTypeAvailable:(long)source;
+ (NSArray<NSString *> *)availableMediaTypesForSourceType:(long)source;
@property(nonatomic) long sourceType;
@property(nonatomic, copy) NSArray<NSString *> *mediaTypes;
@property(nonatomic, weak) id<UIImagePickerControllerDelegate, UINavigationControllerDelegate> delegate;
@end
@class NSProgress, NSError;
@interface NSItemProvider : NSObject
- (BOOL)hasItemConformingToTypeIdentifier:(NSString *)type;
- (NSProgress *)loadDataRepresentationForTypeIdentifier:(NSString *)type
                                      completionHandler:(void (^)(NSData *data, NSError *error))completion;
@end
@interface PHPickerResult : NSObject
@property(readonly) NSItemProvider *itemProvider;
@end
@interface PHPickerFilter : NSObject
+ (instancetype)imagesFilter;
@end
@interface PHPickerConfiguration : NSObject
@property(nonatomic, copy) PHPickerFilter *filter;
@property(nonatomic) long selectionLimit;
@end
@protocol PHPickerViewControllerDelegate @end
@interface PHPickerViewController : UIViewController
- (instancetype)initWithConfiguration:(PHPickerConfiguration *)configuration;
@property(nonatomic, weak) id<PHPickerViewControllerDelegate> delegate;
@end
#endif

static int exact_pixel(NSData *data) {
    static const unsigned char expected[] = {
#include "pixel.inc"
    };
    return data.length == sizeof(expected) && !memcmp(data.bytes, expected, sizeof(expected));
}

@interface PhotoProbePage : UIViewController <PHPickerViewControllerDelegate, UIImagePickerControllerDelegate,
                                               UINavigationControllerDelegate>
@property(nonatomic, strong) UIViewController *lastPicker;
@property(nonatomic, strong) UIButton *openedFrom;
@property(nonatomic) unsigned openings, callbacks;
@end

@implementation PhotoProbePage
- (UIButton *)button:(NSString *)title action:(SEL)action color:(UIColor *)color {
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
    [stack addArrangedSubview:[self button:@"Choose with PhotosUI" action:@selector(openModern:) color:[UIColor blueColor]]];
    [stack addArrangedSubview:[self button:@"Choose with UIImagePicker" action:@selector(openLegacy:) color:[UIColor blackColor]]];
    self.view = stack;
}

- (void)showPicker:(UIViewController *)picker from:(UIButton *)button kind:(const char *)kind {
    self.lastPicker = picker;
    self.openedFrom = button;
    printf("PhotoPickerProbe: open=%u kind=%s\n", ++self.openings, kind);
    fflush(0);
    [self presentViewController:picker animated:NO completion:nil];
}

- (void)openModern:(UIButton *)button {
    if (self.presentedViewController) return;
    PHPickerConfiguration *config = [PHPickerConfiguration new];
    config.filter = [PHPickerFilter imagesFilter];
    config.selectionLimit = 1;
    PHPickerViewController *picker = [[PHPickerViewController alloc] initWithConfiguration:config];
    picker.delegate = self;
    [self showPicker:picker from:button kind:"modern"];
}

- (void)openLegacy:(UIButton *)button {
    if (self.presentedViewController) return;
    BOOL available = [UIImagePickerController isSourceTypeAvailable:UIImagePickerControllerSourceTypePhotoLibrary];
    BOOL images = [[UIImagePickerController availableMediaTypesForSourceType:UIImagePickerControllerSourceTypePhotoLibrary]
        containsObject:@"public.image"];
    printf("PhotoPickerProbe: legacy available=%d images=%d\n", available, images);
    fflush(0);
    if (!available || !images) return;
    UIImagePickerController *picker = [UIImagePickerController new];
    picker.sourceType = UIImagePickerControllerSourceTypePhotoLibrary;
    picker.mediaTypes = [NSArray arrayWithObject:@"public.image"];
    picker.delegate = self;
    [self showPicker:picker from:button kind:"legacy"];
}

- (void)picker:(PHPickerViewController *)picker didFinishPicking:(NSArray<PHPickerResult *> *)results {
    unsigned attempt = self.openings;
    printf("PhotoPickerProbe: modern callback=%u open=%u current=%d results=%lu\n", ++self.callbacks,
           attempt, picker == self.lastPicker, (unsigned long)results.count);
    fflush(0);
    NSItemProvider *provider = results.firstObject.itemProvider;
    self.lastPicker = nil;
    [self.openedFrom setTitle:provider ? @"PhotosUI: item received" : @"PhotosUI: no selection" forState:UIControlStateNormal];
    [picker dismissViewControllerAnimated:NO completion:^{
        if (!provider) return;
        BOOL supportsPNG = [provider hasItemConformingToTypeIdentifier:@"public.png"];
        [provider loadDataRepresentationForTypeIdentifier:@"public.png" completionHandler:^(NSData *data, NSError *error) {
            printf("PhotoPickerProbe: provider open=%u png=%d bytes=%lu exact=%d error=%d\n", attempt,
                   supportsPNG, (unsigned long)data.length, exact_pixel(data), error != nil);
            fflush(0);
        }];
    }];
}

- (void)dismissLegacy:(UIImagePickerController *)picker {
    unsigned attempt = self.openings;
    [picker dismissViewControllerAnimated:NO completion:^{
        printf("PhotoPickerProbe: legacy dismissed open=%u restored=%d\n", attempt,
               self.presentedViewController == nil);
        fflush(0);
    }];
}

- (void)imagePickerController:(UIImagePickerController *)picker didFinishPickingMediaWithInfo:(NSDictionary *)info {
    NSURL *url = info[UIImagePickerControllerImageURL];
    UIImage *image = info[UIImagePickerControllerOriginalImage];
    NSString *type = info[UIImagePickerControllerMediaType];
    NSData *data = [url isFileURL] ? [NSData dataWithContentsOfURL:url] : nil;
    CGSize size = image.size;
    int exact = exact_pixel(data);
    printf("PhotoPickerProbe: legacy callback=%u open=%u current=%d typeImage=%d pixel=%d fileURL=%d bytes=%lu exact=%d\n",
           ++self.callbacks, self.openings, picker == self.lastPicker, [type isEqualToString:@"public.image"],
           image != nil && size.width == 1 && size.height == 1, [url isFileURL], (unsigned long)data.length, exact);
    fflush(0);
    self.lastPicker = nil;
    [self.openedFrom setTitle:exact ? @"UIImagePicker: image bytes match" : @"UIImagePicker: image bytes differ"
                     forState:UIControlStateNormal];
    [self dismissLegacy:picker];
}

- (void)imagePickerControllerDidCancel:(UIImagePickerController *)picker {
    printf("PhotoPickerProbe: legacy cancel callback=%u open=%u current=%d\n", ++self.callbacks,
           self.openings, picker == self.lastPicker);
    fflush(0);
    self.lastPicker = nil;
    [self.openedFrom setTitle:@"UIImagePicker: cancelled" forState:UIControlStateNormal];
    [self dismissLegacy:picker];
}
@end

@interface PhotoProbeApp : UIResponder <UIApplicationDelegate> @end
@implementation PhotoProbeApp @end
@interface PhotoProbeScene : UIResponder <UIWindowSceneDelegate>
@property(nonatomic, strong) UIWindow *window;
@end
@implementation PhotoProbeScene
- (void)scene:(UIScene *)scene willConnectToSession:(UISceneSession *)session options:(UISceneConnectionOptions *)options {
    self.window = [[UIWindow alloc] initWithWindowScene:(UIWindowScene *)scene];
    self.window.rootViewController = [PhotoProbePage new];
    [self.window makeKeyAndVisible];
}
@end

int main(int argc, char **argv) {
    @autoreleasepool { return UIApplicationMain(argc, argv, nil, @"PhotoProbeApp"); }
}
