#if __has_include(<UIKit/UIKit.h>)
#import <UIKit/UIKit.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#else
#import "EditAPI.h"
struct __sFILE;
extern int printf(const char *, ...);
extern int fflush(struct __sFILE *);
extern char *getenv(const char *);
extern int strcmp(const char *, const char *);
extern int strncmp(const char *, const char *, __SIZE_TYPE__);
extern __SIZE_TYPE__ strlen(const char *);
#endif

static NSString *const sourcePhrase = @"Mango river stone";
static NSString *const targetWord = @"Mango";
static NSString *const multilinePhrase = @"Alpha beta\nGamma delta";
static NSString *const readonlyPhrase = @"Cedar note";
static NSString *const securePhrase = @"Secret42";

/* Only the nonce-scoped PC peer enables clipboard metadata observations. */
static BOOL privateReplay(void) {
    const char *nonce = getenv("IOSWINE_EDIT_NONCE"), *socket = getenv("IOSWINE_CLIPBOARD_SOCKET");
    const char *bridge = getenv("IOSWINE_CLIPBOARD_BRIDGE");
    static const char prefix[] = "@ioswine-edit-pc.";
    return nonce && strlen(nonce) == 32 && bridge && !strcmp(bridge, "1") && socket &&
        !strncmp(socket, prefix, sizeof(prefix) - 1) && !strcmp(socket + sizeof(prefix) - 1, nonce);
}

@interface EditProbeRootView : UIView
@end
@implementation EditProbeRootView
- (void)touchesBegan:(id)touches withEvent:(id)event {
    printf("EditProbeOutside: tap\n");
    fflush(0);
    [self.nextResponder touchesBegan:touches withEvent:event];
}
@end

static void appendToken(char *buf, unsigned long cap, unsigned long *used, const char *tok) {
    if (!tok || !tok[0] || *used + 2 >= cap) return;
    if (*used > 0) buf[(*used)++] = ',';
    while (*tok && *used + 1 < cap) {
        char c = *tok++;
        if (c == ',' || c == '\n' || c == '\r' || c == ' ') c = '_';
        else if ((unsigned char)c < 0x20 || (unsigned char)c > 0x7e) c = '?';
        buf[(*used)++] = c;
    }
    buf[*used] = '\0';
}

static const char *standardActionName(SEL action) {
    if (!action) return 0;
    if (action == @selector(select:)) return "select";
    if (action == @selector(selectAll:)) return "selectAll";
    if (action == @selector(copy:)) return "copy";
    if (action == @selector(cut:)) return "cut";
    if (action == @selector(paste:)) return "paste";
    return 0;
}

static void collectMenuActions(NSArray *elements, char *buf, unsigned long cap,
                               unsigned long *used, int depth, BOOL secure) {
    if (!elements || depth > 6) return;
    NSUInteger count = elements.count;
    for (NSUInteger i = 0; i < count; i++) {
        id el = [elements objectAtIndex:i];
        if (!el) continue;
        if ([el respondsToSelector:@selector(children)]) {
            NSArray *kids = [(UIMenu *)el children];
            if (kids && kids.count > 0) {
                collectMenuActions(kids, buf, cap, used, depth + 1, secure);
                continue;
            }
        }
        const char *std = 0;
        if ([el respondsToSelector:@selector(action)]) {
            std = standardActionName([(UICommand *)el action]);
        }
        if (std) {
            appendToken(buf, cap, used, std);
        } else if ([el respondsToSelector:@selector(title)]) {
            NSString *title = [(UIMenuElement *)el title];
            if (secure && ![title isEqualToString:@"Copy"] && ![title isEqualToString:@"Cut"] &&
                ![title isEqualToString:@"Paste"] && ![title isEqualToString:@"Select All"] &&
                ![title isEqualToString:@"Select"]) continue;
            const char *utf8 = title ? title.UTF8String : 0;
            if (utf8 && utf8[0]) appendToken(buf, cap, used, utf8);
        }
    }
}

@interface EditProbePage : UIViewController <UITextFieldDelegate, UITextViewDelegate> {
    UITextField *_source;
    UITextField *_destination;
    UITextField *_secure;
    UITextView *_readonly;
    UITextView *_multiline;
    UILabel *_status;
    BOOL _replay;
    unsigned _sourceEdits, _destinationEdits;
}
@end

@implementation EditProbePage
- (UITextField *)addFieldIn:(UIView *)root atY:(double)y label:(NSString *)title {
    UILabel *label = [UILabel new];
    label.frame = (CGRect){{24, y - 32}, {312, 26}};
    label.text = title;
    [root addSubview:label];

    UITextField *field = [UITextField new];
    field.frame = (CGRect){{24, y}, {312, 48}};
    field.borderStyle = UITextBorderStyleRoundedRect;
    field.font = [UIFont systemFontOfSize:20];
    field.delegate = self;
    [field addTarget:self action:@selector(editingChanged:) forControlEvents:UIControlEventEditingChanged];
    [root addSubview:field];
    return field;
}

- (void)loadView {
    _replay = privateReplay();
    UIView *root = [EditProbeRootView new];
    root.backgroundColor = [UIColor systemBackgroundColor];

    /* Top row (y=54..116): read-only selectable UITextView + secure UITextField. */
    UILabel *roLabel = [UILabel new];
    roLabel.frame = (CGRect){{24, 54}, {150, 20}};
    roLabel.font = [UIFont systemFontOfSize:14];
    roLabel.text = @"Read-only";
    [root addSubview:roLabel];

    _readonly = [UITextView new];
    _readonly.frame = (CGRect){{24, 76}, {150, 40}};
    _readonly.backgroundColor = [UIColor secondarySystemBackgroundColor];
    _readonly.font = [UIFont systemFontOfSize:17];
    _readonly.editable = NO;
    _readonly.selectable = YES;
    _readonly.scrollEnabled = NO;
    _readonly.text = readonlyPhrase;
    _readonly.delegate = self;
    [root addSubview:_readonly];

    UILabel *secLabel = [UILabel new];
    secLabel.frame = (CGRect){{186, 54}, {150, 20}};
    secLabel.font = [UIFont systemFontOfSize:14];
    secLabel.text = @"Secure";
    [root addSubview:secLabel];

    _secure = [UITextField new];
    _secure.frame = (CGRect){{186, 76}, {150, 40}};
    _secure.borderStyle = UITextBorderStyleRoundedRect;
    _secure.font = [UIFont systemFontOfSize:17];
    _secure.secureTextEntry = YES;
    _secure.text = securePhrase;
    _secure.delegate = self;
    [_secure addTarget:self action:@selector(editingChanged:) forControlEvents:UIControlEventEditingChanged];
    [root addSubview:_secure];

    /* Middle rows (y=136..384): original Source, Destination, and Status frames unchanged. */
    _source = [self addFieldIn:root atY:168 label:@"Source"];
    _source.text = sourcePhrase;
    _destination = [self addFieldIn:root atY:288 label:@"Destination"];
    _destination.placeholder = @"Empty";
    _status = [UILabel new];
    _status.frame = (CGRect){{24, 356}, {312, 28}};
    _status.text = @"No active field";
    [root addSubview:_status];

    /* Lower row (y=392..524, above keyboard at y=538): multiline UITextView + Outside tap strip. */
    UILabel *multiLabel = [UILabel new];
    multiLabel.frame = (CGRect){{24, 392}, {180, 22}};
    multiLabel.font = [UIFont systemFontOfSize:14];
    multiLabel.text = @"Multiline";
    [root addSubview:multiLabel];

    UILabel *outsideHint = [UILabel new];
    outsideHint.frame = (CGRect){{224, 392}, {112, 22}};
    outsideHint.font = [UIFont systemFontOfSize:14];
    outsideHint.text = @"Outside";
    outsideHint.userInteractionEnabled = NO;
    [root addSubview:outsideHint];

    _multiline = [UITextView new];
    _multiline.frame = (CGRect){{24, 416}, {312, 108}};
    _multiline.backgroundColor = [UIColor secondarySystemBackgroundColor];
    _multiline.font = [UIFont systemFontOfSize:18];
    _multiline.editable = YES;
    _multiline.selectable = YES;
    _multiline.text = multilinePhrase;
    _multiline.delegate = self;
    [root addSubview:_multiline];

    self.view = root;
}

- (const char *)nameForControl:(UIView *)control {
    if (control == _source) return "source";
    if (control == _destination) return "destination";
    if (control == _secure) return "secure";
    if (control == _readonly) return "readonly";
    if (control == _multiline) return "multiline";
    return "unknown";
}

- (NSString *)fixtureForControl:(UIView *)control {
    if (control == _source) return sourcePhrase;
    if (control == _destination) return targetWord;
    if (control == _secure) return securePhrase;
    if (control == _readonly) return readonlyPhrase;
    if (control == _multiline) return multilinePhrase;
    return @"";
}

- (void)readSelectionFrom:(id)control start:(long *)outStart length:(long *)outLength {
    long start = -1, length = -1;
    UITextRange *range = [control selectedTextRange];
    if (range) {
        start = [control offsetFromPosition:[control beginningOfDocument] toPosition:range.start];
        length = [control offsetFromPosition:range.start toPosition:range.end];
    }
    *outStart = start;
    *outLength = length;
}

/* Locate the existing English menu label in the guest window. The PC taps its
 * center via hostpresent. Never send an action, set a range, or assign text. */
- (void)reportTarget:(const char *)target view:(UIView *)view rect:(CGRect)rect field:(UITextField *)field {
    UIWindow *window = self.view.window;
    UIWindow *owner = view.window;
    if (!owner || !window || rect.size.height <= 0) return;
    CGPoint middle = {rect.origin.x + rect.size.width / 2, rect.origin.y + rect.size.height / 2};
    CGPoint p = [view convertPoint:middle toView:owner];
    if (owner != window) p = [window convertPoint:p fromWindow:owner];
    CGRect b = window.bounds;
    double x = (p.x - b.origin.x) / b.size.width, y = (p.y - b.origin.y) / b.size.height;
    if (!(x > 0 && x < 1 && y > 0 && y < 1)) return;
    long start, length;
    [self readSelectionFrom:field start:&start length:&length];
    printf("EditTarget: field=%s start=%ld length=%ld target=%s point=%.6f,%.6f\n",
           [self nameForControl:field], start, length, target, x, y);
}

- (void)findMenuLabels:(UIView *)view field:(UITextField *)field {
    if (view.hidden || view.alpha < 0.01 || [view isKindOfClass:[UITextField class]] ||
        [view isKindOfClass:[UITextView class]]) return;
    NSString *title = [view isKindOfClass:[UILabel class]] ? ((UILabel *)view).text : nil;
    if (!title && [view isKindOfClass:[UIControl class]] && view.isAccessibilityElement) title = view.accessibilityLabel;
    if ([title isEqualToString:@"Select All"] || [title isEqualToString:@"Copy"] ||
        [title isEqualToString:@"Cut"] || [title isEqualToString:@"Paste"]) {
        [self reportTarget:title.UTF8String view:view rect:view.bounds field:field];
    }
    NSArray *children = view.subviews;
    for (NSUInteger i = 0; i < children.count; ++i) [self findMenuLabels:[children objectAtIndex:i] field:field];
}

- (void)sampleReplay {
    if (_secure.isFirstResponder) {
        long start, length;
        [self readSelectionFrom:_secure start:&start length:&length];
        printf("EditSecure: selected=%d canCopy=%d canCut=%d\n", length > 0,
               [_secure canPerformAction:@selector(copy:) withSender:nil],
               [_secure canPerformAction:@selector(cut:) withSender:nil]);
        fflush(0);
        return;
    }
    UITextField *field = _source.isFirstResponder ? _source : _destination;
    if (!field.isFirstResponder) return;
    const char *name = [self nameForControl:field];
    long start, length;
    [self readSelectionFrom:field start:&start length:&length];
    UIPasteboard *board = [UIPasteboard generalPasteboard];
    printf("EditState: field=%s start=%ld length=%ld sourceExact=%d sourceEmpty=%d destExact=%d destEmpty=%d "
           "sourceEdits=%u destEdits=%u changeCount=%ld\n", name, start, length,
           [_source.text isEqualToString:sourcePhrase], !_source.text.length,
           [_destination.text isEqualToString:sourcePhrase], !_destination.text.length,
           _sourceEdits, _destinationEdits, board ? board.changeCount : -1L);
    UITextRange *range = field.selectedTextRange;
    if (range) {
        CGRect rect = length ? [field firstRectForRange:range] : [field caretRectForPosition:range.start];
        [self reportTarget:"selection" view:field rect:rect field:field];
    }
    NSArray *windows = field.window.windowScene.windows;
    for (NSUInteger i = 0; i < windows.count; ++i) [self findMenuLabels:[windows objectAtIndex:i] field:field];
    fflush(0);
}

- (void)report:(const char *)event control:(UIView *)control text:(NSString *)text {
    const char *name = [self nameForControl:control];
    long start = -1, length = -1;
    [self readSelectionFrom:control start:&start length:&length];
    if (start >= 0 && length >= 0) {
        _status.text = [NSString stringWithFormat:@"%s: start %ld, length %ld", name, start, length];
    } else {
        _status.text = [NSString stringWithFormat:@"%s: no range", name];
    }
    BOOL matchesFixture = text ? [text isEqualToString:[self fixtureForControl:control]] : NO;
    /* Never log raw text contents (especially for the secure field). */
    printf("EditProbe: %s field=%s start=%ld length=%ld textLength=%lu matchesFixture=%d\n",
           event, name, start, length, (unsigned long)(text ? text.length : 0), (int)matchesFixture);
    UIWindow *window = control.window;
    UIWindowScene *scene = window.windowScene;
    printf("EditProbeWindow: field=%s firstResponder=%d keyWindow=%d scene=%s activationState=%ld\n",
           name, (int)control.isFirstResponder, (int)window.isKeyWindow, scene ? "yes" : "no",
           scene ? (long)scene.activationState : -1L);
    fflush(0);
    if (_replay && (control == _source || control == _destination || control == _secure))
        [self performSelector:@selector(sampleReplay) withObject:nil afterDelay:0.1];
}

- (void)reportMenuForControl:(UIView *)control start:(long)start length:(long)length
            suggestedActions:(NSArray *)actions fallbackTag:(const char *)fallbackTag {
    const char *name = [self nameForControl:control];
    BOOL canSelect = [control canPerformAction:@selector(select:) withSender:nil];
    BOOL canSelectAll = [control canPerformAction:@selector(selectAll:) withSender:nil];
    BOOL canCopy = [control canPerformAction:@selector(copy:) withSender:nil];
    BOOL canCut = [control canPerformAction:@selector(cut:) withSender:nil];
    BOOL canPaste = [control canPerformAction:@selector(paste:) withSender:nil];
    char offered[256];
    unsigned long used = 0;
    offered[0] = '\0';
    if (actions) {
        collectMenuActions(actions, offered, sizeof(offered), &used, 0, control == _secure);
    }
    const char *offeredStr = used > 0 ? offered : (fallbackTag ? fallbackTag : "none");
    printf("EditProbeMenu: field=%s start=%ld length=%ld canSelect=%d canSelectAll=%d canCopy=%d canCut=%d canPaste=%d offered=%s\n",
           name, start, length,
           (int)canSelect, (int)canSelectAll, (int)canCopy, (int)canCut, (int)canPaste, offeredStr);
    fflush(0);
}

/* UITextFieldDelegate */
- (void)textFieldDidBeginEditing:(UITextField *)field { [self report:"focus" control:field text:field.text]; }
- (void)textFieldDidChangeSelection:(UITextField *)field { [self report:"selection" control:field text:field.text]; }
- (void)editingChanged:(UITextField *)field {
    if (field == _source) ++_sourceEdits;
    if (field == _destination) ++_destinationEdits;
    [self report:"edit" control:field text:field.text];
}

- (UIMenu *)textField:(UITextField *)field editMenuForCharactersInRange:(NSRange)range suggestedActions:(NSArray *)suggestedActions {
    [self reportMenuForControl:field start:(long)range.location length:(long)range.length
              suggestedActions:suggestedActions fallbackTag:"none"];
    return nil;
}

- (void)textField:(UITextField *)field willPresentEditMenuWithAnimator:(id<UIEditMenuInteractionAnimating>)animator {
    if (_replay) [animator addCompletion:^{ [self sampleReplay]; }];
    long start = -1, length = -1;
    [self report:"menu-will-present" control:field text:field.text];
    [self readSelectionFrom:field start:&start length:&length];
    [self reportMenuForControl:field start:start length:length suggestedActions:nil fallbackTag:"present"];
}

- (void)textField:(UITextField *)field willDismissEditMenuWithAnimator:(id<UIEditMenuInteractionAnimating>)animator {
    [self report:"menu-will-dismiss" control:field text:field.text];
}

/* UITextViewDelegate */
- (void)textViewDidBeginEditing:(UITextView *)textView { [self report:"focus" control:textView text:textView.text]; }
- (void)textViewDidChangeSelection:(UITextView *)textView { [self report:"selection" control:textView text:textView.text]; }
- (void)textViewDidChange:(UITextView *)textView { [self report:"edit" control:textView text:textView.text]; }

- (UIMenu *)textView:(UITextView *)textView editMenuForTextInRange:(NSRange)range suggestedActions:(NSArray *)suggestedActions {
    [self reportMenuForControl:textView start:(long)range.location length:(long)range.length
              suggestedActions:suggestedActions fallbackTag:"none"];
    return nil;
}

- (void)textView:(UITextView *)textView willPresentEditMenuWithAnimator:(id<UIEditMenuInteractionAnimating>)animator {
    long start = -1, length = -1;
    [self report:"menu-will-present" control:textView text:textView.text];
    [self readSelectionFrom:textView start:&start length:&length];
    [self reportMenuForControl:textView start:start length:length suggestedActions:nil fallbackTag:"present"];
}

- (void)textView:(UITextView *)textView willDismissEditMenuWithAnimator:(id<UIEditMenuInteractionAnimating>)animator {
    [self report:"menu-will-dismiss" control:textView text:textView.text];
}
@end

@interface EditProbeApp : UIResponder <UIApplicationDelegate>
@end
@implementation EditProbeApp
@end

@interface EditProbeScene : UIResponder <UIWindowSceneDelegate>
@property(nonatomic, strong) UIWindow *window;
@end
@implementation EditProbeScene
- (void)scene:(UIScene *)scene willConnectToSession:(UISceneSession *)session options:(UISceneConnectionOptions *)options {
    self.window = [[UIWindow alloc] initWithWindowScene:(UIWindowScene *)scene];
    self.window.rootViewController = [EditProbePage new];
    [self.window makeKeyAndVisible];
}
@end

int main(int argc, char **argv) {
    @autoreleasepool { return UIApplicationMain(argc, argv, nil, @"EditProbeApp"); }
}
