/* Additional public declarations for the SDK-free fixture build. */
#import "../TapLamp/UIKitAPI.h"

#define YES ((BOOL)1)

typedef struct { double x, y; } CGPoint;
typedef struct { double width, height; } CGSize;
typedef struct { CGPoint origin; CGSize size; } CGRect;
typedef struct { NSUInteger location, length; } NSRange;
typedef enum : long { UITextBorderStyleRoundedRect = 3 } UITextBorderStyle;
enum { UIControlEventEditingChanged = 1UL << 17 };

@interface NSObject (EditProbeRuntime)
+ (Class)class;
- (BOOL)isKindOfClass:(Class)cls;
- (BOOL)respondsToSelector:(SEL)selector;
- (void)performSelector:(SEL)selector withObject:(id)object afterDelay:(double)delay;
@end

@interface NSArray : NSObject
@property(nonatomic, readonly) NSUInteger count;
- (id)objectAtIndex:(NSUInteger)index;
@end

@interface UIResponder (EditProbeActions)
@property(nonatomic, readonly) UIResponder *nextResponder;
- (BOOL)isFirstResponder;
- (BOOL)canPerformAction:(SEL)action withSender:(id)sender;
- (void)touchesBegan:(id)touches withEvent:(id)event;
- (void)select:(id)sender;
- (void)selectAll:(id)sender;
- (void)copy:(id)sender;
- (void)cut:(id)sender;
- (void)paste:(id)sender;
@end

@interface UIView (EditProbeGeometry)
@property(nonatomic) CGRect frame;
@property(nonatomic, readonly) CGRect bounds;
@property(nonatomic, readonly) NSArray *subviews;
@property(nonatomic, getter=isHidden) BOOL hidden;
@property(nonatomic) double alpha;
@property(nonatomic, readonly) BOOL isAccessibilityElement;
@property(nonatomic, copy) NSString *accessibilityLabel;
- (CGPoint)convertPoint:(CGPoint)point toView:(UIView *)view;
@property(nonatomic, readonly) UIWindow *window;
@property(nonatomic, getter=isUserInteractionEnabled) BOOL userInteractionEnabled;
- (void)addSubview:(UIView *)view;
@end

@interface UIScene : UIResponder
@property(nonatomic, readonly) long activationState;
@end
@interface UIWindowScene : UIScene
@property(nonatomic, readonly) NSArray *windows;
@end
@interface UIWindow (EditProbeSceneState)
@property(nonatomic, readonly) UIWindowScene *windowScene;
- (CGPoint)convertPoint:(CGPoint)point fromWindow:(UIWindow *)window;
- (BOOL)isKeyWindow;
@end

@interface UIColor (EditProbeColors)
+ (UIColor *)systemBackgroundColor;
+ (UIColor *)secondarySystemBackgroundColor;
@end

@interface NSString : NSObject
+ (instancetype)stringWithFormat:(NSString *)format, ...;
@property(nonatomic, readonly) NSUInteger length;
@property(nonatomic, readonly) const char *UTF8String;
- (BOOL)isEqualToString:(NSString *)string;
@end

@interface UIPasteboard : NSObject
+ (instancetype)generalPasteboard;
@property(nonatomic, readonly) long changeCount;
@end

@interface UIFont : NSObject
+ (UIFont *)systemFontOfSize:(double)size;
@end

@interface UILabel : UIView
@property(nonatomic, copy) NSString *text;
@property(nonatomic, strong) UIFont *font;
@end

@interface UIMenuElement : NSObject
@property(nonatomic, readonly, copy) NSString *title;
@end

@interface UIMenu : UIMenuElement
@property(nonatomic, readonly, copy) NSArray *children;
@end

@interface UICommand : UIMenuElement
@property(nonatomic, readonly) SEL action;
@end

@class UITextPosition;
@interface UITextRange : NSObject
@property(nonatomic, readonly) UITextPosition *start;
@property(nonatomic, readonly) UITextPosition *end;
@end

@protocol UITextFieldDelegate
@end
@protocol UITextViewDelegate
@end
@protocol UIEditMenuInteractionAnimating
- (void)addCompletion:(void (^)(void))completion;
@end

@interface UITextField : UIControl
@property(nonatomic, copy) NSString *text;
@property(nonatomic, copy) NSString *placeholder;
@property(nonatomic, strong) UIFont *font;
@property(nonatomic) UITextBorderStyle borderStyle;
@property(nonatomic, getter=isSecureTextEntry) BOOL secureTextEntry;
@property(nonatomic, weak) id<UITextFieldDelegate> delegate;
@property(nonatomic, readonly) UITextRange *selectedTextRange;
@property(nonatomic, readonly) UITextPosition *beginningOfDocument;
- (CGRect)caretRectForPosition:(UITextPosition *)position;
- (CGRect)firstRectForRange:(UITextRange *)range;
- (long)offsetFromPosition:(UITextPosition *)from toPosition:(UITextPosition *)to;
@end

@interface UITextView : UIView
@property(nonatomic, copy) NSString *text;
@property(nonatomic, strong) UIFont *font;
@property(nonatomic, getter=isEditable) BOOL editable;
@property(nonatomic, getter=isSelectable) BOOL selectable;
@property(nonatomic, getter=isScrollEnabled) BOOL scrollEnabled;
@property(nonatomic, weak) id<UITextViewDelegate> delegate;
@property(nonatomic, readonly) UITextRange *selectedTextRange;
@property(nonatomic, readonly) UITextPosition *beginningOfDocument;
- (long)offsetFromPosition:(UITextPosition *)from toPosition:(UITextPosition *)to;
@end
