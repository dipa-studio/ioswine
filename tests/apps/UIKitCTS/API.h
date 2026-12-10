/* Public arm64 iOS declarations for UIKitCTS (no SDK on the build host).
 * Values follow the iOS 18 SDK headers; keep Darwin libc/framework headers out. */
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#define nil ((void *)0)
#define Nil ((Class)0)
typedef signed char BOOL_unused;
typedef _Bool BOOL;
#define YES ((BOOL)1)
#define NO ((BOOL)0)
typedef long NSInteger;
typedef unsigned long NSUInteger;
typedef double CGFloat;
typedef double NSTimeInterval;
typedef struct CGPoint { CGFloat x, y; } CGPoint;
typedef struct CGSize { CGFloat width, height; } CGSize;
typedef struct CGRect { CGPoint origin; CGSize size; } CGRect;
typedef struct CGAffineTransform { CGFloat a, b, c, d, tx, ty; } CGAffineTransform;
typedef struct UIEdgeInsets { CGFloat top, left, bottom, right; } UIEdgeInsets;
typedef struct NSDirectionalEdgeInsets { CGFloat top, leading, bottom, trailing; } NSDirectionalEdgeInsets;
typedef struct _NSRange { NSUInteger location, length; } NSRange;
typedef struct CATransform3D {
    CGFloat m11, m12, m13, m14, m21, m22, m23, m24, m31, m32, m33, m34, m41, m42, m43, m44;
} CATransform3D;
typedef struct CGColor *CGColorRef;
typedef struct CGImage *CGImageRef;
typedef const struct CGPath *CGPathRef;
typedef struct CGPath *CGMutablePathRef;
typedef struct CGContext *CGContextRef;
typedef struct CGColorSpace *CGColorSpaceRef;
typedef const void *CFTypeRef;

static inline CGRect CGRectMake(CGFloat x, CGFloat y, CGFloat w, CGFloat h) { return (CGRect){{x, y}, {w, h}}; }
static inline CGPoint CGPointMake(CGFloat x, CGFloat y) { return (CGPoint){x, y}; }
static inline CGSize CGSizeMake(CGFloat w, CGFloat h) { return (CGSize){w, h}; }
static inline UIEdgeInsets UIEdgeInsetsMake(CGFloat t, CGFloat l, CGFloat b, CGFloat r) { return (UIEdgeInsets){t, l, b, r}; }
#define CGRectZero CGRectMake(0, 0, 0, 0)

/* libc / libdispatch / libobjc */
int printf(const char *, ...) __attribute__((format(printf, 1, 2)));
int snprintf(char *, size_t, const char *, ...) __attribute__((format(printf, 3, 4)));
struct __sFILE;
int fflush(struct __sFILE *);
char *getenv(const char *);
int strcmp(const char *, const char *), strncmp(const char *, const char *, size_t);
char *strstr(const char *, const char *);
size_t strlen(const char *);
void exit(int) __attribute__((noreturn));
double sin(double), cos(double);
typedef struct dispatch_queue_s *dispatch_queue_t;
extern struct dispatch_queue_s _dispatch_main_q;
#define dispatch_get_main_queue() (&_dispatch_main_q)
void dispatch_after(uint64_t, dispatch_queue_t, void (^)(void));
void dispatch_async(dispatch_queue_t, void (^)(void));
uint64_t dispatch_time(uint64_t, int64_t);
#define DISPATCH_TIME_NOW 0ull
#define NSEC_PER_SEC 1000000000ull
uint64_t clock_gettime_nsec_np(int);
Class objc_getClass(const char *);
id objc_getAssociatedObject(id, const void *);
void objc_setAssociatedObject(id, const void *, id, uintptr_t);

/* CoreGraphics */
CGMutablePathRef CGPathCreateMutable(void);
void CGPathMoveToPoint(CGMutablePathRef, const CGAffineTransform *, CGFloat, CGFloat);
void CGPathAddLineToPoint(CGMutablePathRef, const CGAffineTransform *, CGFloat, CGFloat);
void CGPathAddEllipseInRect(CGMutablePathRef, const CGAffineTransform *, CGRect);
void CGPathAddRect(CGMutablePathRef, const CGAffineTransform *, CGRect);
void CGPathAddArc(CGMutablePathRef, const CGAffineTransform *, CGFloat, CGFloat, CGFloat, CGFloat, CGFloat, bool);
void CGPathAddCurveToPoint(CGMutablePathRef, const CGAffineTransform *, CGFloat, CGFloat, CGFloat, CGFloat, CGFloat, CGFloat);
void CGPathCloseSubpath(CGMutablePathRef);
void CGPathRelease(CGPathRef);
void CGContextSetFillColorWithColor(CGContextRef, CGColorRef);
void CGContextFillEllipseInRect(CGContextRef, CGRect);
void CGContextFillRect(CGContextRef, CGRect);
extern const CGAffineTransform CGAffineTransformIdentity;
CGAffineTransform CGAffineTransformMakeRotation(CGFloat);
CGAffineTransform CGAffineTransformMakeScale(CGFloat, CGFloat);

/* ---------- Foundation ---------- */
@class NSString, NSArray, NSDictionary, NSData;
__attribute__((objc_root_class))
@interface NSObject { Class isa; }
+ (instancetype)alloc;
+ (instancetype)new;
+ (Class)class;
- (instancetype)init;
- (Class)class;
- (BOOL)isKindOfClass:(Class)cls;
- (BOOL)respondsToSelector:(SEL)sel;
- (id)performSelector:(SEL)sel;
- (id)valueForKey:(NSString *)key;
- (void)setValue:(id)value forKey:(NSString *)key;
- (NSString *)description;
@end

@protocol NSCopying @end
@interface NSString : NSObject <NSCopying>
+ (instancetype)stringWithUTF8String:(const char *)s;
- (instancetype)initWithCString:(const char *)s encoding:(NSUInteger)enc;
+ (instancetype)stringWithFormat:(NSString *)fmt, ... __attribute__((format(__NSString__, 1, 2)));
- (const char *)UTF8String;
- (NSUInteger)length;
- (BOOL)isEqualToString:(NSString *)other;
- (NSString *)stringByAppendingString:(NSString *)s;
- (NSString *)stringByAppendingPathComponent:(NSString *)s;
- (NSRange)rangeOfString:(NSString *)s;
- (double)doubleValue;
- (BOOL)writeToFile:(NSString *)path atomically:(BOOL)a encoding:(NSUInteger)enc error:(id *)err;
@end
@interface NSMutableString : NSString
+ (instancetype)string;
- (void)appendString:(NSString *)s;
- (void)appendFormat:(NSString *)fmt, ... __attribute__((format(__NSString__, 1, 2)));
@end
typedef struct { unsigned long state; id __unsafe_unretained *itemsPtr; unsigned long *mutationsPtr; unsigned long extra[5]; } NSFastEnumerationState;
@protocol NSFastEnumeration
- (NSUInteger)countByEnumeratingWithState:(NSFastEnumerationState *)s objects:(id __unsafe_unretained[])b count:(NSUInteger)n;
@end
@interface NSArray<ObjectType> : NSObject <NSFastEnumeration>
+ (instancetype)arrayWithObjects:(const id[])objects count:(NSUInteger)count;
- (NSUInteger)count;
- (ObjectType)objectAtIndex:(NSUInteger)i;
- (ObjectType)objectAtIndexedSubscript:(NSUInteger)i;
- (ObjectType)firstObject;
@end
@interface NSMutableArray<ObjectType> : NSArray<ObjectType>
+ (instancetype)array;
- (void)addObject:(ObjectType)o;
@end
@interface NSDictionary<K, V> : NSObject
+ (instancetype)dictionaryWithObjects:(const id[])objects forKeys:(const id[])keys count:(NSUInteger)count;
- (V)objectForKey:(K)key;
- (V)objectForKeyedSubscript:(K)key;
@end
@interface NSNumber : NSObject
+ (NSNumber *)numberWithInt:(int)v;
+ (NSNumber *)numberWithInteger:(NSInteger)v;
+ (NSNumber *)numberWithDouble:(double)v;
+ (NSNumber *)numberWithFloat:(float)v;
+ (NSNumber *)numberWithBool:(BOOL)v;
+ (NSNumber *)numberWithLong:(long)v;
+ (NSNumber *)numberWithUnsignedLong:(unsigned long)v;
@end
@interface NSValue : NSObject
@end
@interface NSData : NSObject
- (BOOL)writeToFile:(NSString *)path atomically:(BOOL)a;
@end
@interface NSURL : NSObject
+ (instancetype)URLWithString:(NSString *)s;
@end
@interface NSDate : NSObject
+ (instancetype)date;
+ (instancetype)dateWithTimeIntervalSince1970:(NSTimeInterval)t;
@end
@interface NSBundle : NSObject
+ (NSBundle *)mainBundle;
- (NSDictionary *)infoDictionary;
- (NSString *)bundlePath;
@end
@interface NSProcessInfo : NSObject
+ (NSProcessInfo *)processInfo;
- (NSArray<NSString *> *)arguments;
- (NSDictionary<NSString *, NSString *> *)environment;
@end
@interface NSLocale : NSObject
+ (instancetype)localeWithLocaleIdentifier:(NSString *)s;
@end
@interface NSException : NSObject
- (NSString *)name;
- (NSString *)reason;
@end
void NSSetUncaughtExceptionHandler(void (*)(NSException *));
NSArray *NSSearchPathForDirectoriesInDomains(NSUInteger dir, NSUInteger mask, BOOL expand);
NSString *NSHomeDirectory(void);
extern NSString *const NSForegroundColorAttributeName, *const NSFontAttributeName,
    *const NSUnderlineStyleAttributeName, *const NSStrikethroughStyleAttributeName, *const NSKernAttributeName,
    *const NSBackgroundColorAttributeName, *const NSLinkAttributeName, *const NSParagraphStyleAttributeName,
    *const NSShadowAttributeName, *const NSStrokeWidthAttributeName, *const NSStrokeColorAttributeName;
@interface NSAttributedString : NSObject
- (instancetype)initWithString:(NSString *)s;
- (instancetype)initWithString:(NSString *)s attributes:(NSDictionary *)attrs;
+ (NSAttributedString *)attributedStringWithAttachment:(id)attachment;
@end
@interface NSMutableAttributedString : NSAttributedString
- (void)appendAttributedString:(NSAttributedString *)s;
@end
@interface NSTextAttachment : NSObject
+ (instancetype)textAttachmentWithImage:(id)image; /* iOS 13 */
@end
@interface NSShadow : NSObject
@property(nonatomic) CGSize shadowOffset;
@property(nonatomic) CGFloat shadowBlurRadius;
@property(nonatomic, strong) id shadowColor;
@end

/* ---------- QuartzCore ---------- */
@class UIColor;
@interface CALayer : NSObject
+ (instancetype)layer;
@property CGRect frame, bounds;
@property CGPoint position, anchorPoint;
@property CGFloat cornerRadius, borderWidth, shadowRadius, zPosition;
@property float opacity, shadowOpacity;
@property CGSize shadowOffset;
@property CGColorRef backgroundColor, borderColor, shadowColor;
@property CGPathRef shadowPath;
@property BOOL masksToBounds;
@property(getter=isHidden) BOOL hidden;
@property(strong) id contents;
@property CGRect contentsCenter;
@property CGFloat contentsScale;
@property(copy) NSString *contentsGravity;
@property(strong) CALayer *mask;
@property NSUInteger maskedCorners;
@property(copy) NSString *cornerCurve;
@property(strong) id compositingFilter;
@property(copy) NSArray *filters, *backgroundFilters;
@property(weak) id delegate;
- (CGRect)convertRect:(CGRect)r toLayer:(CALayer *)l;
@property CATransform3D transform, sublayerTransform;
@property(readonly) NSArray *sublayers;
- (void)addSublayer:(CALayer *)l;
- (void)addAnimation:(id)anim forKey:(NSString *)key;
- (void)renderInContext:(CGContextRef)ctx;
@end
@interface CAGradientLayer : CALayer
@property(copy) NSArray *colors, *locations;
@property CGPoint startPoint, endPoint;
@property(copy) NSString *type;
@end
@interface CAShapeLayer : CALayer
@property CGPathRef path;
@property CGColorRef fillColor, strokeColor;
@property CGFloat lineWidth, strokeStart, strokeEnd, lineDashPhase, miterLimit;
@property(copy) NSArray *lineDashPattern;
@property(copy) NSString *lineCap, *lineJoin, *fillRule;
@end
@interface CATextLayer : CALayer
@property(copy) id string;
@property CGFloat fontSize, contentsScale;
@property CGColorRef foregroundColor;
@end
@interface CAReplicatorLayer : CALayer
@property NSInteger instanceCount;
@property CATransform3D instanceTransform;
@property float instanceAlphaOffset;
@end
@interface CAEmitterCell : NSObject
+ (instancetype)emitterCell;
@property(strong) id contents;
@property float birthRate, lifetime, velocityRange, emissionRange, scale, scaleRange, alphaSpeed, spin;
@property CGFloat velocity, yAcceleration, emissionLongitude;
@property CGColorRef color;
@property float redRange, greenRange, blueRange;
@end
@interface CAEmitterLayer : CALayer
@property(copy) NSArray *emitterCells;
@property CGPoint emitterPosition;
@property CGSize emitterSize;
@property(copy) NSString *emitterShape, *renderMode;
@property float birthRate;
@end
@interface CAAnimation : NSObject
+ (instancetype)animation;
@property NSTimeInterval duration;
@property float repeatCount;
@property BOOL autoreverses;
@end
@interface CABasicAnimation : CAAnimation
+ (instancetype)animationWithKeyPath:(NSString *)path;
@property(strong) id fromValue, toValue;
@end
@interface CADisplayLink : NSObject
@end
extern NSString *const kCAGradientLayerAxial, *const kCAGradientLayerRadial, *const kCAGradientLayerConic;
extern NSString *const kCAFillRuleEvenOdd, *const kCALineCapRound, *const kCALineJoinRound, *const kCALineCapSquare;
extern NSString *const kCACornerCurveContinuous;
extern NSString *const kCAEmitterLayerPoint, *const kCAEmitterLayerLine, *const kCAEmitterLayerAdditive,
    *const kCAEmitterLayerOldestFirst;
CATransform3D CATransform3DMakeRotation(CGFloat, CGFloat, CGFloat, CGFloat);
CATransform3D CATransform3DMakeTranslation(CGFloat, CGFloat, CGFloat);
CATransform3D CATransform3DRotate(CATransform3D, CGFloat, CGFloat, CGFloat, CGFloat);
extern const CATransform3D CATransform3DIdentity;
@interface NSValue (CA)
+ (NSValue *)valueWithCATransform3D:(CATransform3D)t;
@end
@interface CATransaction : NSObject
+ (void)flush;
@end

/* ---------- UIKit ---------- */
@class UINavigationController, UIView, UIViewController, UIWindow, UIWindowScene, UIScene, UISceneSession, UISceneConnectionOptions,
    UIImage, UIFont, UITraitCollection, UIScreen, UIMenu, UIAction, UIBarButtonItem, UINavigationItem,
    UIPresentationController, UIPopoverPresentationController, UISheetPresentationController,
    UISearchController, UITableView, UITableViewCell, UICollectionView, UICollectionViewCell, UILabel,
    UIButtonConfiguration, UIListContentConfiguration, UIDatePicker, UIContextMenuConfiguration,
    UIContextMenuInteraction, UISwipeActionsConfiguration, UIApplication, UIEvent, UITabBarItem;

@protocol UIApplicationDelegate @end
@protocol UISceneDelegate @end
@protocol UIWindowSceneDelegate <UISceneDelegate> @end
@protocol UITableViewDataSource @end
@protocol UITableViewDelegate @end
@protocol UIPickerViewDataSource @end
@protocol UIPickerViewDelegate @end
@protocol UIPopoverPresentationControllerDelegate @end
@protocol UIContextMenuInteractionDelegate @end
@protocol UIScrollViewDelegate @end
@protocol UISearchResultsUpdating @end
@protocol UICoordinateSpace
@property(readonly) CGRect bounds;
@end
@protocol UITextFieldDelegate @end

enum {
    UIControlStateNormal = 0, UIControlStateHighlighted = 1, UIControlStateDisabled = 2, UIControlStateSelected = 4,
    UIControlEventTouchUpInside = 1 << 6, UIControlEventValueChanged = 1 << 12, UIControlEventPrimaryActionTriggered = 1 << 13,
};
enum { UIButtonTypeCustom = 0, UIButtonTypeSystem = 1, UIButtonTypeDetailDisclosure = 2, UIButtonTypeContactAdd = 5, UIButtonTypeClose = 7 };
enum { UIAlertControllerStyleActionSheet = 0, UIAlertControllerStyleAlert = 1 };
enum { UIAlertActionStyleDefault = 0, UIAlertActionStyleCancel = 1, UIAlertActionStyleDestructive = 2 };
enum { UIModalPresentationFullScreen = 0, UIModalPresentationPageSheet = 1, UIModalPresentationFormSheet = 2,
       UIModalPresentationOverFullScreen = 5, UIModalPresentationPopover = 7, UIModalPresentationNone = -1,
       UIModalPresentationAutomatic = -2 };
enum { UIBlurEffectStyleExtraLight = 0, UIBlurEffectStyleLight = 1, UIBlurEffectStyleDark = 2, UIBlurEffectStyleRegular = 4,
       UIBlurEffectStyleProminent = 5, UIBlurEffectStyleSystemUltraThinMaterial = 6, UIBlurEffectStyleSystemThinMaterial = 7,
       UIBlurEffectStyleSystemMaterial = 8, UIBlurEffectStyleSystemThickMaterial = 9, UIBlurEffectStyleSystemChromeMaterial = 10 };
enum { UIVibrancyEffectStyleLabel = 0, UIVibrancyEffectStyleSecondaryLabel = 1, UIVibrancyEffectStyleFill = 4 };
enum { UITableViewStylePlain = 0, UITableViewStyleGrouped = 1, UITableViewStyleInsetGrouped = 2 };
enum { UITableViewCellStyleDefault = 0, UITableViewCellStyleValue1 = 1, UITableViewCellStyleValue2 = 2, UITableViewCellStyleSubtitle = 3 };
enum { UITableViewCellAccessoryNone = 0, UITableViewCellAccessoryDisclosureIndicator = 1,
       UITableViewCellAccessoryDetailDisclosureButton = 2, UITableViewCellAccessoryCheckmark = 3, UITableViewCellAccessoryDetailButton = 4 };
enum { UIContextualActionStyleNormal = 0, UIContextualActionStyleDestructive = 1 };
enum { UIDatePickerModeTime = 0, UIDatePickerModeDate = 1, UIDatePickerModeDateAndTime = 2, UIDatePickerModeCountDownTimer = 3 };
enum { UIDatePickerStyleAutomatic = 0, UIDatePickerStyleWheels = 1, UIDatePickerStyleCompact = 2, UIDatePickerStyleInline = 3 };
enum { UIActivityIndicatorViewStyleMedium = 100, UIActivityIndicatorViewStyleLarge = 101 };
enum { UIProgressViewStyleDefault = 0, UIProgressViewStyleBar = 1 };
enum { UITextBorderStyleNone = 0, UITextBorderStyleLine = 1, UITextBorderStyleBezel = 2, UITextBorderStyleRoundedRect = 3 };
enum { UIKeyboardTypeDefault = 0, UIKeyboardTypeURL = 3, UIKeyboardTypeNumberPad = 4, UIKeyboardTypeEmailAddress = 7, UIKeyboardTypeDecimalPad = 8 };
enum { UIReturnKeyDefault = 0, UIReturnKeyGo = 1, UIReturnKeySearch = 6, UIReturnKeySend = 7, UIReturnKeyDone = 9 };
enum { UITextAutocorrectionTypeDefault = 0, UITextAutocorrectionTypeNo = 1, UITextAutocorrectionTypeYes = 2 };
enum { UITextFieldViewModeNever = 0, UITextFieldViewModeWhileEditing = 1, UITextFieldViewModeAlways = 3 };
enum { UIUserInterfaceStyleUnspecified = 0, UIUserInterfaceStyleLight = 1, UIUserInterfaceStyleDark = 2 };
enum { UIImageSymbolWeightUltraLight = 1, UIImageSymbolWeightThin, UIImageSymbolWeightLight, UIImageSymbolWeightRegular,
       UIImageSymbolWeightMedium, UIImageSymbolWeightSemibold, UIImageSymbolWeightBold, UIImageSymbolWeightHeavy,
       UIImageSymbolWeightBlack };
enum { UIImageSymbolScaleSmall = 1, UIImageSymbolScaleMedium = 2, UIImageSymbolScaleLarge = 3 };
enum { UIImageRenderingModeAutomatic = 0, UIImageRenderingModeAlwaysOriginal = 1, UIImageRenderingModeAlwaysTemplate = 2 };
enum { UIViewContentModeScaleToFill = 0, UIViewContentModeScaleAspectFit = 1, UIViewContentModeScaleAspectFill = 2, UIViewContentModeCenter = 4 };
enum { NSTextAlignmentLeft = 0, NSTextAlignmentCenter = 1, NSTextAlignmentRight = 2, NSTextAlignmentNatural = 4 };
enum { NSLineBreakByWordWrapping = 0, NSLineBreakByTruncatingTail = 4, NSLineBreakByTruncatingMiddle = 5 };
enum { UILayoutConstraintAxisHorizontal = 0, UILayoutConstraintAxisVertical = 1 };
enum { UIStackViewDistributionFill = 0, UIStackViewDistributionFillEqually = 1, UIStackViewDistributionEqualSpacing = 3 };
enum { UIStackViewAlignmentFill = 0, UIStackViewAlignmentLeading = 1, UIStackViewAlignmentCenter = 3, UIStackViewAlignmentTrailing = 4 };
enum { UIBarButtonSystemItemDone = 0, UIBarButtonSystemItemCancel = 1, UIBarButtonSystemItemEdit = 2, UIBarButtonSystemItemAdd = 4,
       UIBarButtonSystemItemFlexibleSpace = 5, UIBarButtonSystemItemFixedSpace = 6, UIBarButtonSystemItemCompose = 7,
       UIBarButtonSystemItemAction = 9, UIBarButtonSystemItemSearch = 12, UIBarButtonSystemItemRefresh = 13,
       UIBarButtonSystemItemTrash = 16, UIBarButtonSystemItemPlay = 17, UIBarButtonSystemItemClose = 24 };
enum { UIBarButtonItemStylePlain = 0, UIBarButtonItemStyleDone = 2 };
enum { UIButtonConfigurationCornerStyleCapsule = 4 };
enum { UIButtonConfigurationSizeMini = 0, UIButtonConfigurationSizeSmall = 1, UIButtonConfigurationSizeMedium = 2, UIButtonConfigurationSizeLarge = 3 };
enum { UIMenuElementAttributesDisabled = 1, UIMenuElementAttributesDestructive = 2 };
enum { UIMenuOptionsDisplayInline = 1, UIMenuOptionsSingleSelection = 32, UIMenuOptionsDisplayAsPalette = 128 };
enum { UIMenuElementStateOff = 0, UIMenuElementStateOn = 1 };
enum { UIImpactFeedbackStyleLight = 0, UIImpactFeedbackStyleMedium = 1, UIImpactFeedbackStyleHeavy = 2,
       UIImpactFeedbackStyleSoft = 3, UIImpactFeedbackStyleRigid = 4 };
enum { UINotificationFeedbackTypeSuccess = 0, UINotificationFeedbackTypeWarning = 1, UINotificationFeedbackTypeError = 2 };
enum { UISearchBarStyleDefault = 0, UISearchBarStyleProminent = 1, UISearchBarStyleMinimal = 2 };
enum { UINavigationItemLargeTitleDisplayModeAutomatic = 0, UINavigationItemLargeTitleDisplayModeAlways = 1,
       UINavigationItemLargeTitleDisplayModeNever = 2 };
enum { UICollectionLayoutListAppearancePlain = 0, UICollectionLayoutListAppearanceGrouped = 1,
       UICollectionLayoutListAppearanceInsetGrouped = 2, UICollectionLayoutListAppearanceSidebar = 3 };
enum { UIRectCornerTopLeft = 1, UIRectCornerTopRight = 2, UIRectCornerBottomLeft = 4, UIRectCornerBottomRight = 8, UIRectCornerAllCorners = 15 };
enum { UIStatusBarStyleDefault = 0, UIStatusBarStyleLightContent = 1, UIStatusBarStyleDarkContent = 3 };
enum { UIWindowLevelAlertValue = 2000 };
enum { UIUnderlineStyleSingle = 1, UIUnderlineStyleThick = 2 };
enum { UIDataDetectorTypePhoneNumber = 1, UIDataDetectorTypeLink = 2, UIDataDetectorTypeAll = ~0UL };
enum { UIScrollViewIndicatorStyleDefault = 0 };
enum { UIPopoverArrowDirectionUp = 1, UIPopoverArrowDirectionDown = 2, UIPopoverArrowDirectionAny = 15 };
enum { NSUTF8StringEncoding = 4 };
enum { NSDocumentDirectory = 9, NSUserDomainMask = 1 };
enum { UIFontDescriptorTraitBold = 1 << 1, UIFontDescriptorTraitItalic = 1 << 0 };
enum { UIViewAnimationOptionRepeat = 1 << 3, UIViewAnimationOptionAutoreverse = 1 << 4, UIViewAnimationOptionCurveLinear = 3 << 16 };

typedef NSString *UIFontTextStyle;
extern UIFontTextStyle const UIFontTextStyleLargeTitle, UIFontTextStyleTitle1, UIFontTextStyleTitle2, UIFontTextStyleTitle3,
    UIFontTextStyleHeadline, UIFontTextStyleSubheadline, UIFontTextStyleBody, UIFontTextStyleCallout,
    UIFontTextStyleFootnote, UIFontTextStyleCaption1, UIFontTextStyleCaption2;
extern NSString *const UIContentSizeCategoryExtraSmall, *const UIContentSizeCategoryLarge,
    *const UIContentSizeCategoryExtraExtraExtraLarge, *const UIContentSizeCategoryAccessibilityExtraExtraExtraLarge;
extern const CGFloat UIFontWeightUltraLight, UIFontWeightThin, UIFontWeightLight, UIFontWeightRegular, UIFontWeightMedium,
    UIFontWeightSemibold, UIFontWeightBold, UIFontWeightHeavy, UIFontWeightBlack;
extern NSString *const UIFontDescriptorSystemDesignRounded, *const UIFontDescriptorSystemDesignSerif,
    *const UIFontDescriptorSystemDesignMonospaced;
extern NSString *const UIActivityTypeAirDrop;
extern const CGFloat UITableViewAutomaticDimension;

@interface UIColor : NSObject
+ (UIColor *)colorWithRed:(CGFloat)r green:(CGFloat)g blue:(CGFloat)b alpha:(CGFloat)a;
+ (UIColor *)colorWithWhite:(CGFloat)w alpha:(CGFloat)a;
+ (UIColor *)colorWithHue:(CGFloat)h saturation:(CGFloat)s brightness:(CGFloat)b alpha:(CGFloat)a;
+ (UIColor *)colorWithDynamicProvider:(UIColor * (^)(UITraitCollection *))provider;
+ (UIColor *)clearColor;
+ (UIColor *)blackColor;
+ (UIColor *)whiteColor;
+ (UIColor *)redColor;
+ (UIColor *)greenColor;
+ (UIColor *)blueColor;
+ (UIColor *)orangeColor;
+ (UIColor *)yellowColor;
+ (UIColor *)purpleColor;
+ (UIColor *)grayColor;
+ (UIColor *)darkGrayColor;
+ (UIColor *)lightGrayColor;
+ (UIColor *)systemRedColor;
+ (UIColor *)systemGreenColor;
+ (UIColor *)systemBlueColor;
+ (UIColor *)systemOrangeColor;
+ (UIColor *)systemYellowColor;
+ (UIColor *)systemPinkColor;
+ (UIColor *)systemPurpleColor;
+ (UIColor *)systemTealColor;
+ (UIColor *)systemIndigoColor;
+ (UIColor *)systemMintColor;
+ (UIColor *)systemCyanColor;
+ (UIColor *)systemBrownColor;
+ (UIColor *)systemGrayColor;
+ (UIColor *)systemGray2Color;
+ (UIColor *)systemGray3Color;
+ (UIColor *)systemGray4Color;
+ (UIColor *)systemGray5Color;
+ (UIColor *)systemGray6Color;
+ (UIColor *)labelColor;
+ (UIColor *)secondaryLabelColor;
+ (UIColor *)tertiaryLabelColor;
+ (UIColor *)quaternaryLabelColor;
+ (UIColor *)linkColor;
+ (UIColor *)placeholderTextColor;
+ (UIColor *)separatorColor;
+ (UIColor *)opaqueSeparatorColor;
+ (UIColor *)systemBackgroundColor;
+ (UIColor *)secondarySystemBackgroundColor;
+ (UIColor *)tertiarySystemBackgroundColor;
+ (UIColor *)systemGroupedBackgroundColor;
+ (UIColor *)secondarySystemGroupedBackgroundColor;
+ (UIColor *)systemFillColor;
+ (UIColor *)secondarySystemFillColor;
+ (UIColor *)tintColor;
- (CGColorRef)CGColor;
- (void)setFill;
- (void)setStroke;
- (UIColor *)colorWithAlphaComponent:(CGFloat)a;
- (UIColor *)resolvedColorWithTraitCollection:(UITraitCollection *)tc;
- (BOOL)getRed:(CGFloat *)r green:(CGFloat *)g blue:(CGFloat *)b alpha:(CGFloat *)a;
@end

@interface UIFontDescriptor : NSObject
- (UIFontDescriptor *)fontDescriptorWithDesign:(NSString *)design;
- (UIFontDescriptor *)fontDescriptorWithSymbolicTraits:(uint32_t)traits;
@end
@interface UIFont : NSObject
+ (UIFont *)systemFontOfSize:(CGFloat)size;
+ (UIFont *)systemFontOfSize:(CGFloat)size weight:(CGFloat)weight;
+ (UIFont *)boldSystemFontOfSize:(CGFloat)size;
+ (UIFont *)italicSystemFontOfSize:(CGFloat)size;
+ (UIFont *)monospacedSystemFontOfSize:(CGFloat)size weight:(CGFloat)weight;
+ (UIFont *)monospacedDigitSystemFontOfSize:(CGFloat)size weight:(CGFloat)weight;
+ (UIFont *)preferredFontForTextStyle:(UIFontTextStyle)style;
+ (UIFont *)preferredFontForTextStyle:(UIFontTextStyle)style compatibleWithTraitCollection:(UITraitCollection *)tc;
+ (UIFont *)fontWithName:(NSString *)name size:(CGFloat)size;
+ (UIFont *)fontWithDescriptor:(UIFontDescriptor *)d size:(CGFloat)size;
@property(readonly) UIFontDescriptor *fontDescriptor;
@property(readonly) NSString *fontName, *familyName;
@property(readonly) CGFloat pointSize, lineHeight, ascender, descender;
@end

@interface UITraitCollection : NSObject
+ (UITraitCollection *)currentTraitCollection;
+ (UITraitCollection *)traitCollectionWithPreferredContentSizeCategory:(NSString *)c;
+ (UITraitCollection *)traitCollectionWithUserInterfaceStyle:(NSInteger)s;
@property(readonly) NSInteger userInterfaceStyle, horizontalSizeClass, verticalSizeClass, userInterfaceIdiom,
    layoutDirection, displayGamut, forceTouchCapability, accessibilityContrast, legibilityWeight, activeAppearance;
@property(readonly) CGFloat displayScale;
@property(readonly) NSString *preferredContentSizeCategory;
@end

@interface UIImageConfiguration : NSObject
@end
@interface UIImageSymbolConfiguration : UIImageConfiguration
+ (instancetype)configurationWithPointSize:(CGFloat)size weight:(NSInteger)weight scale:(NSInteger)scale;
+ (instancetype)configurationWithPointSize:(CGFloat)size weight:(NSInteger)weight;
+ (instancetype)configurationWithWeight:(NSInteger)weight;
+ (instancetype)configurationWithScale:(NSInteger)scale;
+ (instancetype)configurationWithTextStyle:(UIFontTextStyle)style;
+ (instancetype)configurationWithHierarchicalColor:(UIColor *)c;
+ (instancetype)configurationWithPaletteColors:(NSArray<UIColor *> *)colors;
+ (instancetype)configurationPreferringMulticolor;
- (instancetype)configurationByApplyingConfiguration:(UIImageConfiguration *)other;
@end
@interface UIImage : NSObject
+ (UIImage *)systemImageNamed:(NSString *)name;
+ (UIImage *)systemImageNamed:(NSString *)name withConfiguration:(UIImageConfiguration *)c;
+ (UIImage *)systemImageNamed:(NSString *)name variableValue:(double)v withConfiguration:(UIImageConfiguration *)c;
+ (UIImage *)imageNamed:(NSString *)name;
@property(readonly) CGSize size;
@property(readonly) CGFloat scale;
@property(readonly) CGImageRef CGImage;
- (UIImage *)imageWithRenderingMode:(NSInteger)mode;
- (UIImage *)imageWithTintColor:(UIColor *)c renderingMode:(NSInteger)mode;
- (UIImage *)imageWithConfiguration:(UIImageConfiguration *)c;
- (UIImage *)resizableImageWithCapInsets:(UIEdgeInsets)insets;
- (void)drawInRect:(CGRect)r;
@end
NSData *UIImagePNGRepresentation(UIImage *);

@interface UIGraphicsImageRendererFormat : NSObject
+ (instancetype)preferredFormat;
@property CGFloat scale;
@property BOOL opaque;
@end
@interface UIGraphicsImageRendererContext : NSObject
@property(readonly) CGContextRef CGContext;
@end
@interface UIGraphicsImageRenderer : NSObject
- (instancetype)initWithSize:(CGSize)size;
- (instancetype)initWithBounds:(CGRect)bounds format:(UIGraphicsImageRendererFormat *)f;
- (UIImage *)imageWithActions:(void (^)(UIGraphicsImageRendererContext *ctx))actions;
@end

@interface UIBezierPath : NSObject
+ (instancetype)bezierPath;
+ (instancetype)bezierPathWithRect:(CGRect)r;
+ (instancetype)bezierPathWithOvalInRect:(CGRect)r;
+ (instancetype)bezierPathWithRoundedRect:(CGRect)r cornerRadius:(CGFloat)c;
+ (instancetype)bezierPathWithRoundedRect:(CGRect)r byRoundingCorners:(NSUInteger)corners cornerRadii:(CGSize)radii;
+ (instancetype)bezierPathWithArcCenter:(CGPoint)c radius:(CGFloat)r startAngle:(CGFloat)s endAngle:(CGFloat)e clockwise:(BOOL)cw;
- (void)moveToPoint:(CGPoint)p;
- (void)addLineToPoint:(CGPoint)p;
- (void)addQuadCurveToPoint:(CGPoint)p controlPoint:(CGPoint)c;
- (void)closePath;
- (void)appendPath:(UIBezierPath *)p;
- (void)fill;
- (void)stroke;
@property(readonly) CGPathRef CGPath;
@property CGFloat lineWidth;
@property BOOL usesEvenOddFillRule;
@end

@interface UIResponder : NSObject
- (BOOL)becomeFirstResponder;
- (BOOL)resignFirstResponder;
@property(readonly) BOOL isFirstResponder;
@end

@interface NSLayoutAnchor : NSObject
- (id)constraintEqualToAnchor:(NSLayoutAnchor *)a;
- (id)constraintEqualToAnchor:(NSLayoutAnchor *)a constant:(CGFloat)c;
- (id)constraintGreaterThanOrEqualToAnchor:(NSLayoutAnchor *)a constant:(CGFloat)c;
- (id)constraintEqualToConstant:(CGFloat)c;
@end
@interface NSLayoutConstraint : NSObject
+ (void)activateConstraints:(NSArray *)c;
@property BOOL active;
@property float priority;
@end
@interface UILayoutGuide : NSObject
@property(readonly) NSLayoutAnchor *topAnchor, *bottomAnchor, *leadingAnchor, *trailingAnchor, *widthAnchor,
    *heightAnchor, *centerXAnchor, *centerYAnchor;
@property(readonly) CGRect layoutFrame;
@end

@interface UIView : UIResponder
- (instancetype)initWithFrame:(CGRect)frame;
@property CGRect frame, bounds;
@property CGPoint center;
@property CGAffineTransform transform;
@property(strong) UIColor *backgroundColor, *tintColor;
@property CGFloat alpha;
@property(getter=isHidden) BOOL hidden;
@property(getter=isUserInteractionEnabled) BOOL userInteractionEnabled;
@property BOOL clipsToBounds, translatesAutoresizingMaskIntoConstraints;
@property NSInteger contentMode, tag, overrideUserInterfaceStyle;
@property NSUInteger autoresizingMask;
@property(readonly) CALayer *layer;
@property(readonly) UIView *superview;
@property(readonly) NSArray<UIView *> *subviews;
@property(readonly) UIWindow *window;
@property(readonly) UIEdgeInsets safeAreaInsets;
@property UIEdgeInsets layoutMargins;
@property NSDirectionalEdgeInsets directionalLayoutMargins;
@property(strong) UIView *maskView;
@property(readonly) UILayoutGuide *safeAreaLayoutGuide, *layoutMarginsGuide, *readableContentGuide, *keyboardLayoutGuide;
@property(readonly) NSLayoutAnchor *topAnchor, *bottomAnchor, *leadingAnchor, *trailingAnchor, *widthAnchor,
    *heightAnchor, *centerXAnchor, *centerYAnchor;
@property(readonly) UITraitCollection *traitCollection;
@property(readonly) NSArray *interactions;
- (void)addSubview:(UIView *)v;
- (void)removeFromSuperview;
- (void)addInteraction:(id)i;
- (BOOL)endEditing:(BOOL)force;
- (void)setContentHuggingPriority:(float)p forAxis:(NSInteger)axis;
- (void)bringSubviewToFront:(UIView *)v;
- (void)setNeedsLayout;
- (void)layoutIfNeeded;
- (void)layoutSubviews;
- (void)sizeToFit;
- (CGSize)sizeThatFits:(CGSize)s;
- (CGPoint)convertPoint:(CGPoint)p toView:(UIView *)v;
- (CGRect)convertRect:(CGRect)r toView:(UIView *)v;
- (BOOL)drawViewHierarchyInRect:(CGRect)r afterScreenUpdates:(BOOL)u;
+ (void)animateWithDuration:(NSTimeInterval)d delay:(NSTimeInterval)delay options:(NSUInteger)o
                 animations:(void (^)(void))a completion:(void (^)(BOOL))c;
+ (void)animateWithDuration:(NSTimeInterval)d delay:(NSTimeInterval)delay usingSpringWithDamping:(CGFloat)damp
      initialSpringVelocity:(CGFloat)v options:(NSUInteger)o animations:(void (^)(void))a completion:(void (^)(BOOL))c;
@end

@interface UILabel : UIView
@property(copy) NSString *text;
@property(copy) NSAttributedString *attributedText;
@property(strong) UIFont *font;
@property(strong) UIColor *textColor;
@property NSInteger textAlignment, numberOfLines, lineBreakMode;
@property BOOL adjustsFontForContentSizeCategory, adjustsFontSizeToFitWidth;
@end
@interface UIImageView : UIView
- (instancetype)initWithImage:(UIImage *)image;
@property(strong) UIImage *image;
@property(copy) UIImageConfiguration *preferredSymbolConfiguration;
@end
@interface UIStackView : UIView
- (instancetype)initWithArrangedSubviews:(NSArray<UIView *> *)views;
@property NSInteger axis, distribution, alignment;
@property CGFloat spacing;
@property BOOL layoutMarginsRelativeArrangement;
- (void)addArrangedSubview:(UIView *)v;
- (void)setCustomSpacing:(CGFloat)s afterView:(UIView *)v;
@end
@interface UIScrollView : UIView
@property CGSize contentSize;
@property CGPoint contentOffset;
@property UIEdgeInsets contentInset;
@property(readonly) UIEdgeInsets adjustedContentInset;
@property CGFloat zoomScale, minimumZoomScale, maximumZoomScale;
@property BOOL alwaysBounceVertical, showsVerticalScrollIndicator, bouncesZoom;
@property(getter=isPagingEnabled) BOOL pagingEnabled;
@property NSInteger contentInsetAdjustmentBehavior;
@property(weak) id delegate;
@property(strong) id refreshControl;
- (void)setZoomScale:(CGFloat)s animated:(BOOL)a;
- (void)setContentOffset:(CGPoint)p animated:(BOOL)a;
- (void)flashScrollIndicators;
@end
@interface UIControl : UIView
@property(getter=isEnabled) BOOL enabled;
@property(getter=isSelected) BOOL selected;
- (void)addTarget:(id)t action:(SEL)a forControlEvents:(NSUInteger)e;
- (void)addAction:(UIAction *)a forControlEvents:(NSUInteger)e;
- (void)sendActionsForControlEvents:(NSUInteger)e;
@property(nonatomic) BOOL showsMenuAsPrimaryAction;
@property(nonatomic, getter=isContextMenuInteractionEnabled) BOOL contextMenuInteractionEnabled;
@end
@interface UIButton : UIControl
+ (instancetype)buttonWithType:(NSInteger)type;
+ (instancetype)buttonWithConfiguration:(UIButtonConfiguration *)c primaryAction:(UIAction *)a;
+ (instancetype)systemButtonWithImage:(UIImage *)i target:(id)t action:(SEL)a;
- (void)setTitle:(NSString *)t forState:(NSUInteger)s;
- (void)setTitleColor:(UIColor *)c forState:(NSUInteger)s;
- (void)setImage:(UIImage *)i forState:(NSUInteger)s;
@property(copy) UIButtonConfiguration *configuration;
@property(copy) UIMenu *menu;
@property BOOL changesSelectionAsPrimaryAction;
@property(readonly) UILabel *titleLabel;
@end
@interface UIBackgroundConfiguration : NSObject
@property(strong) UIColor *backgroundColor;
@property CGFloat cornerRadius;
@end
@interface UIButtonConfiguration : NSObject
+ (instancetype)plainButtonConfiguration;
+ (instancetype)tintedButtonConfiguration;
+ (instancetype)grayButtonConfiguration;
+ (instancetype)filledButtonConfiguration;
+ (instancetype)borderedButtonConfiguration;
+ (instancetype)borderlessButtonConfiguration;
+ (instancetype)borderedProminentButtonConfiguration;
+ (instancetype)borderedTintedButtonConfiguration;
@property(copy) NSString *title, *subtitle;
@property(strong) UIImage *image;
@property NSInteger cornerStyle, buttonSize, imagePlacement;
@property CGFloat imagePadding;
@property BOOL showsActivityIndicator;
@property(strong) UIColor *baseBackgroundColor, *baseForegroundColor;
@property(copy) UIBackgroundConfiguration *background;
@end
@interface UIMenuElement : NSObject
@property(readonly) NSString *title;
@end
@interface UIAction : UIMenuElement
+ (instancetype)actionWithTitle:(NSString *)t image:(UIImage *)i identifier:(NSString *)ident handler:(void (^)(UIAction *))h;
@property NSUInteger attributes;
@property NSInteger state;
@property(copy) NSString *subtitle;
@end
@interface UIMenu : UIMenuElement
+ (instancetype)menuWithTitle:(NSString *)t children:(NSArray *)c;
+ (instancetype)menuWithTitle:(NSString *)t image:(UIImage *)i identifier:(NSString *)ident options:(NSUInteger)o children:(NSArray *)c;
@end
@interface UIDeferredMenuElement : UIMenuElement
@end
@interface UISwitch : UIControl
@property(getter=isOn) BOOL on;
@property(strong) UIColor *onTintColor;
- (void)setOn:(BOOL)on animated:(BOOL)a;
@end
@interface UISlider : UIControl
@property float value, minimumValue, maximumValue;
@property(strong) UIImage *minimumValueImage, *maximumValueImage;
@property(strong) UIColor *minimumTrackTintColor;
@end
@interface UIStepper : UIControl
@property double value, minimumValue, maximumValue, stepValue;
@end
@interface UISegmentedControl : UIControl
- (instancetype)initWithItems:(NSArray *)items;
@property NSInteger selectedSegmentIndex;
@property(strong) UIColor *selectedSegmentTintColor;
@end
@interface UIPageControl : UIControl
@property NSInteger numberOfPages, currentPage, backgroundStyle;
@property(strong) UIColor *pageIndicatorTintColor, *currentPageIndicatorTintColor;
@end
@interface UIProgressView : UIView
- (instancetype)initWithProgressViewStyle:(NSInteger)s;
@property float progress;
@property(strong) UIColor *progressTintColor, *trackTintColor;
@end
@interface UIActivityIndicatorView : UIView
- (instancetype)initWithActivityIndicatorStyle:(NSInteger)s;
@property(strong) UIColor *color;
@property BOOL hidesWhenStopped;
- (void)startAnimating;
@end
@interface UIDatePicker : UIControl
@property NSInteger datePickerMode, preferredDatePickerStyle;
@property(strong) NSDate *date;
@property(strong) NSLocale *locale;
@end
@interface UIPickerView : UIView
@property(weak) id dataSource, delegate;
- (void)selectRow:(NSInteger)r inComponent:(NSInteger)c animated:(BOOL)a;
@end
@interface UIRefreshControl : UIControl
- (void)beginRefreshing;
@property(copy) NSAttributedString *attributedTitle;
@end

@interface UITextField : UIControl
@property(copy) NSString *text, *placeholder;
@property(strong) UIFont *font;
@property(strong) UIColor *textColor;
@property NSInteger borderStyle, keyboardType, returnKeyType, autocorrectionType, clearButtonMode,
    spellCheckingType, autocapitalizationType, keyboardAppearance, leftViewMode;
@property(getter=isSecureTextEntry) BOOL secureTextEntry;
@property(strong) UIView *inputAccessoryView, *leftView, *rightView;
@property(weak) id delegate;
- (void)insertText:(NSString *)t;
@end
@interface UITextView : UIScrollView
@property(copy) NSString *text;
@property(copy) NSAttributedString *attributedText;
@property(strong) UIFont *font;
@property(getter=isEditable) BOOL editable;
@property(getter=isSelectable) BOOL selectable;
@property NSUInteger dataDetectorTypes;
@property NSInteger autocorrectionType, keyboardType;
@property UIEdgeInsets textContainerInset;
@property(strong) UIView *inputAccessoryView;
- (void)insertText:(NSString *)t;
@end
@interface UISearchBar : UIView
@property(copy) NSString *text, *placeholder, *prompt;
@property NSInteger searchBarStyle;
@property BOOL showsCancelButton, showsScopeBar, showsBookmarkButton;
@property(copy) NSArray *scopeButtonTitles;
@property NSInteger selectedScopeButtonIndex;
@property(readonly) UITextField *searchTextField;
@end

@interface UIBarItem : NSObject
@property(copy) NSString *title;
@property(strong) UIImage *image;
@end
@interface UIBarButtonItem : UIBarItem
- (instancetype)initWithBarButtonSystemItem:(NSInteger)i target:(id)t action:(SEL)a;
- (instancetype)initWithTitle:(NSString *)t style:(NSInteger)s target:(id)tg action:(SEL)a;
- (instancetype)initWithImage:(UIImage *)i style:(NSInteger)s target:(id)tg action:(SEL)a;
- (instancetype)initWithTitle:(NSString *)t menu:(UIMenu *)m;
- (instancetype)initWithImage:(UIImage *)i menu:(UIMenu *)m;
- (instancetype)initWithCustomView:(UIView *)v;
+ (instancetype)flexibleSpaceItem;
@property(copy) UIMenu *menu;
@property CGFloat width;
@end
@interface UITabBarItem : UIBarItem
- (instancetype)initWithTitle:(NSString *)t image:(UIImage *)i selectedImage:(UIImage *)s;
- (instancetype)initWithTabBarSystemItem:(NSInteger)item tag:(NSInteger)tag;
@property(copy) NSString *badgeValue;
@end
@interface UINavigationItem : NSObject
@property(copy) NSString *title, *prompt, *backButtonTitle;
@property(strong) UIBarButtonItem *rightBarButtonItem, *leftBarButtonItem;
@property(copy) NSArray *rightBarButtonItems, *leftBarButtonItems;
@property NSInteger largeTitleDisplayMode;
@property(strong) UISearchController *searchController;
@property BOOL hidesSearchBarWhenScrolling;
@property(strong) UIView *titleView;
@end
@interface UIBarAppearance : NSObject
- (void)configureWithDefaultBackground;
- (void)configureWithOpaqueBackground;
- (void)configureWithTransparentBackground;
@property(strong) UIColor *backgroundColor;
@end
@interface UINavigationBarAppearance : UIBarAppearance
@end
@interface UINavigationBar : UIView
@property BOOL prefersLargeTitles;
@property(getter=isTranslucent) BOOL translucent;
@property(copy) UINavigationBarAppearance *standardAppearance, *scrollEdgeAppearance;
@end
@interface UIToolbar : UIView
@property(copy) NSArray *items;
@end
@interface UITabBar : UIView
@end

@interface UIViewController : UIResponder
- (instancetype)initWithNibName:(NSString *)n bundle:(NSBundle *)b;
@property(strong) UIView *view;
@property(copy) NSString *title;
@property(readonly) UINavigationItem *navigationItem;
@property(readonly) UINavigationController *navigationController;
@property(strong) UITabBarItem *tabBarItem;
@property NSInteger modalPresentationStyle, modalTransitionStyle, overrideUserInterfaceStyle;
@property(copy) NSArray *toolbarItems;
@property CGSize preferredContentSize;
@property(getter=isModalInPresentation) BOOL modalInPresentation;
@property(readonly) UIViewController *presentedViewController, *presentingViewController;
@property(readonly) UIPopoverPresentationController *popoverPresentationController;
@property(readonly) UISheetPresentationController *sheetPresentationController;
@property(readonly) UIPresentationController *presentationController;
@property(readonly) UITraitCollection *traitCollection;
@property(readonly) UIEdgeInsets additionalSafeAreaInsets;
- (void)loadView;
- (void)viewDidLoad;
- (void)viewDidAppear:(BOOL)a;
- (void)viewWillAppear:(BOOL)a;
- (void)viewDidLayoutSubviews;
- (void)presentViewController:(UIViewController *)vc animated:(BOOL)a completion:(void (^)(void))c;
- (void)dismissViewControllerAnimated:(BOOL)a completion:(void (^)(void))c;
- (void)addChildViewController:(UIViewController *)c;
- (void)didMoveToParentViewController:(UIViewController *)p;
- (NSInteger)preferredStatusBarStyle;
- (BOOL)prefersStatusBarHidden;
- (void)setNeedsStatusBarAppearanceUpdate;
@end
@interface UINavigationController : UIViewController
- (instancetype)initWithRootViewController:(UIViewController *)vc;
@property(readonly) UINavigationBar *navigationBar;
@property(readonly) UIToolbar *toolbar;
@property(readonly) NSArray *viewControllers;
- (void)pushViewController:(UIViewController *)vc animated:(BOOL)a;
- (UIViewController *)popViewControllerAnimated:(BOOL)a;
- (void)setToolbarHidden:(BOOL)h animated:(BOOL)a;
@property(getter=isToolbarHidden) BOOL toolbarHidden;
@end
@interface UITabBarController : UIViewController
@property(copy) NSArray *viewControllers;
@property NSUInteger selectedIndex;
@property(readonly) UITabBar *tabBar;
@end
@interface UITableViewController : UIViewController
- (instancetype)initWithStyle:(NSInteger)style;
@property(strong) UITableView *tableView;
@end
@interface UIAlertAction : NSObject
+ (instancetype)actionWithTitle:(NSString *)t style:(NSInteger)s handler:(void (^)(UIAlertAction *))h;
@end
@interface UIAlertController : UIViewController
+ (instancetype)alertControllerWithTitle:(NSString *)t message:(NSString *)m preferredStyle:(NSInteger)s;
- (void)addAction:(UIAlertAction *)a;
- (void)addTextFieldWithConfigurationHandler:(void (^)(UITextField *))h;
@property(strong) UIAlertAction *preferredAction;
@end
@interface UIPresentationController : NSObject
@property(weak) id delegate;
@property(readonly) UIView *containerView, *presentedView;
@end
@interface UIPopoverPresentationController : UIPresentationController
@property(strong) UIView *sourceView;
@property CGRect sourceRect;
@property(strong) UIBarButtonItem *barButtonItem;
@property NSUInteger permittedArrowDirections;
@end
@interface UISheetPresentationControllerDetent : NSObject
+ (instancetype)mediumDetent;
+ (instancetype)largeDetent;
@end
@interface UISheetPresentationController : UIPresentationController
@property(copy) NSArray *detents;
@property BOOL prefersGrabberVisible, prefersScrollingExpandsWhenScrolledToEdge, prefersEdgeAttachedInCompactHeight;
@property CGFloat preferredCornerRadius;
@property(copy) NSString *selectedDetentIdentifier, *largestUndimmedDetentIdentifier;
@end
@interface UISearchController : UIViewController
- (instancetype)initWithSearchResultsController:(UIViewController *)c;
@property(readonly) UISearchBar *searchBar;
@property BOOL obscuresBackgroundDuringPresentation;
@property(weak) id searchResultsUpdater;
@end
@interface UIActivityViewController : UIViewController
- (instancetype)initWithActivityItems:(NSArray *)items applicationActivities:(NSArray *)acts;
@end

@interface UITableViewCell : UIView
- (instancetype)initWithStyle:(NSInteger)s reuseIdentifier:(NSString *)r;
@property(readonly) UILabel *textLabel, *detailTextLabel;
@property(readonly) UIImageView *imageView;
@property(readonly) UIView *contentView;
@property NSInteger accessoryType;
@property(strong) UIView *accessoryView;
@property(copy) id contentConfiguration;
@end
@interface UITableViewHeaderFooterView : UIView
@end
@interface UIContextualAction : NSObject
+ (instancetype)contextualActionWithStyle:(NSInteger)s title:(NSString *)t handler:(void (^)(UIContextualAction *, UIView *, void (^)(BOOL)))h;
@property(strong) UIColor *backgroundColor;
@property(strong) UIImage *image;
@end
@interface UISwipeActionsConfiguration : NSObject
+ (instancetype)configurationWithActions:(NSArray *)a;
@property BOOL performsFirstActionWithFullSwipe;
@end
@interface NSIndexPath : NSObject
+ (instancetype)indexPathForRow:(NSInteger)r inSection:(NSInteger)s;
+ (instancetype)indexPathForItem:(NSInteger)i inSection:(NSInteger)s;
@property(readonly) NSInteger row, section, item;
@end
@interface UITableView : UIScrollView
- (instancetype)initWithFrame:(CGRect)f style:(NSInteger)s;
@property(weak) id dataSource, delegate;
@property CGFloat rowHeight, estimatedRowHeight, sectionHeaderTopPadding;
@property(strong) UIView *tableHeaderView, *tableFooterView;
- (void)registerClass:(Class)c forCellReuseIdentifier:(NSString *)r;
- (UITableViewCell *)dequeueReusableCellWithIdentifier:(NSString *)r forIndexPath:(NSIndexPath *)ip;
- (UITableViewCell *)cellForRowAtIndexPath:(NSIndexPath *)ip;
- (CGRect)rectForRowAtIndexPath:(NSIndexPath *)ip;
- (void)reloadData;
- (void)setEditing:(BOOL)e animated:(BOOL)a;
@end
@interface UIListContentConfiguration : NSObject
+ (instancetype)cellConfiguration;
+ (instancetype)subtitleCellConfiguration;
+ (instancetype)valueCellConfiguration;
+ (instancetype)groupedHeaderConfiguration;
@property(copy) NSString *text, *secondaryText;
@property(strong) UIImage *image;
@end
@interface UICollectionViewLayout : NSObject
@end
@interface UICollectionLayoutListConfiguration : NSObject
- (instancetype)initWithAppearance:(NSInteger)a;
@property NSInteger headerMode;
@property(copy) id trailingSwipeActionsConfigurationProvider;
@end
@interface UICollectionViewCompositionalLayout : UICollectionViewLayout
+ (instancetype)layoutWithListConfiguration:(UICollectionLayoutListConfiguration *)c;
@end
@interface UICollectionViewCell : UIView
@property(readonly) UIView *contentView;
@property(copy) id contentConfiguration;
@end
@interface UICollectionViewListCell : UICollectionViewCell
@property(copy) NSArray *accessories;
- (UIListContentConfiguration *)defaultContentConfiguration;
@end
@interface UICellAccessoryDisclosureIndicator : NSObject @end
@interface UICellAccessoryCheckmark : NSObject @end
@interface UICellAccessoryLabel : NSObject
- (instancetype)initWithText:(NSString *)t;
@end
@interface UICollectionViewCellRegistration : NSObject
+ (instancetype)registrationWithCellClass:(Class)c configurationHandler:(void (^)(id cell, NSIndexPath *ip, id item))h;
@end
@interface UICollectionView : UIScrollView
- (instancetype)initWithFrame:(CGRect)f collectionViewLayout:(UICollectionViewLayout *)l;
@property(weak) id dataSource, delegate;
- (id)dequeueConfiguredReusableCellWithRegistration:(UICollectionViewCellRegistration *)r forIndexPath:(NSIndexPath *)ip item:(id)item;
@end

@interface UIVisualEffect : NSObject @end
@interface UIBlurEffect : UIVisualEffect
+ (instancetype)effectWithStyle:(NSInteger)s;
@end
@interface UIVibrancyEffect : UIVisualEffect
+ (instancetype)effectForBlurEffect:(UIBlurEffect *)b style:(NSInteger)s;
@end
@interface UIVisualEffectView : UIView
- (instancetype)initWithEffect:(UIVisualEffect *)e;
@property(readonly) UIView *contentView;
@end

@interface UIContextMenuConfiguration : NSObject
+ (instancetype)configurationWithIdentifier:(id)ident previewProvider:(UIViewController * (^)(void))p
                             actionProvider:(UIMenu * (^)(NSArray *suggested))a;
@end
@interface UIContextMenuInteraction : NSObject
- (instancetype)initWithDelegate:(id)d;
@end

@interface UIFeedbackGenerator : NSObject
- (void)prepare;
@end
@interface UIImpactFeedbackGenerator : UIFeedbackGenerator
- (instancetype)initWithStyle:(NSInteger)s;
- (void)impactOccurred;
- (void)impactOccurredWithIntensity:(CGFloat)i;
@end
@interface UINotificationFeedbackGenerator : UIFeedbackGenerator
- (void)notificationOccurred:(NSInteger)t;
@end
@interface UISelectionFeedbackGenerator : UIFeedbackGenerator
- (void)selectionChanged;
@end

@interface UIScreen : NSObject
+ (UIScreen *)mainScreen;
@property(readonly) CGRect bounds, nativeBounds;
@property(readonly) CGFloat scale, nativeScale, brightness;
@property(readonly) NSInteger maximumFramesPerSecond;
@property(readonly) id<UICoordinateSpace> coordinateSpace, fixedCoordinateSpace;
@property(readonly) UITraitCollection *traitCollection;
@end
@interface UIWindowSceneGeometry : NSObject
@property(readonly) NSInteger interfaceOrientation;
@property(readonly) CGRect systemFrame; /* iOS 26 */
@end
@interface UIStatusBarManager : NSObject
@property(readonly) CGRect statusBarFrame;
@property(readonly) NSInteger statusBarStyle;
@property(readonly, getter=isStatusBarHidden) BOOL statusBarHidden;
@end
@interface UIScene : UIResponder
@property(readonly) NSInteger activationState;
@end
@interface UIWindowScene : UIScene
@property(readonly) UIScreen *screen;
@property(readonly) id<UICoordinateSpace> coordinateSpace;
@property(readonly) NSInteger interfaceOrientation;
@property(readonly) UITraitCollection *traitCollection;
@property(readonly) UIStatusBarManager *statusBarManager;
@property(readonly) UIWindowSceneGeometry *effectiveGeometry;
@property(readonly) NSArray<UIWindow *> *windows;
@property(readonly) UIWindow *keyWindow;
@end
@interface UIWindow : UIView
- (instancetype)initWithWindowScene:(UIWindowScene *)s;
@property(strong) UIViewController *rootViewController;
@property(weak) UIWindowScene *windowScene;
@property CGFloat windowLevel;
@property(readonly, getter=isKeyWindow) BOOL keyWindow;
@property(strong) UIScreen *screen;
- (void)makeKeyAndVisible;
@end
@interface UIApplication : UIResponder
+ (UIApplication *)sharedApplication;
@property(readonly) NSArray *windows;
@property(readonly) UIWindow *keyWindow;
@property(readonly) id connectedScenes;
@property(readonly) CGRect statusBarFrame;
@property(readonly) NSInteger statusBarOrientation, applicationState;
@property(weak) id delegate;
@end
@interface NSSet : NSObject
- (id)anyObject;
- (NSArray *)allObjects;
@end
@interface UIDevice : NSObject
+ (UIDevice *)currentDevice;
@property(readonly) NSString *model, *systemName, *systemVersion, *name, *localizedModel;
@property(readonly) NSInteger userInterfaceIdiom, orientation;
@end

extern int UIApplicationMain(int argc, char **argv, NSString *principal, NSString *delegate);

@interface NSNotification : NSObject
@property(readonly) NSString *name;
@property(readonly) NSDictionary *userInfo;
@end
@interface NSNotificationCenter : NSObject
+ (NSNotificationCenter *)defaultCenter;
- (id)addObserverForName:(NSString *)name object:(id)obj queue:(id)q usingBlock:(void (^)(NSNotification *))b;
@end
@interface NSValue (UIGeometry)
@property(readonly) CGRect CGRectValue;
@end
extern NSString *const UIKeyboardDidShowNotification, *const UIKeyboardDidHideNotification,
    *const UIKeyboardFrameEndUserInfoKey;
