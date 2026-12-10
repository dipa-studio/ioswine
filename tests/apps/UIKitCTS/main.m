/* UIKitCTS: one page per UIKit feature. Each page is shown full screen, set up
 * (presentations, first responder, requested touches), then marked with a
 * "UIKITCTS shot <name>" line so the runner captures the composited frame.
 * Runner protocol (stdout, one line each):
 *   UIKITCTS page <idx> <name> begin
 *   UIKITCTS touch tap <x> <y>                (points, window coordinates)
 *   UIKITCTS touch swipe <x1> <y1> <x2> <y2> <ms>
 *   UIKITCTS text <utf8-hex>                  (commit text through the presenter)
 *   UIKITCTS haptics                          (dump presenter haptic log)
 *   UIKITCTS info <name> <key>=<value> ...    (geometry/state for REPORT.md)
 *   UIKITCTS shot <name>
 *   UIKITCTS done pages=<n>
 * UIKITCTS_ONLY=a,b,c selects pages; UIKITCTS_DWELL=<s> stretches every page. */
#import "API.h"

#define LOG(fmt, ...) do { printf("UIKITCTS " fmt "\n", ##__VA_ARGS__); fflush(0); } while (0)
NSString *NSStringFromClass(Class);
static const char *S(id o) { return o ? [[o description] UTF8String] : "(nil)"; }
const char *object_getClassName(id);
const char *class_getName(Class);
CFTypeRef MGCopyAnswer(CFTypeRef key, CFTypeRef options);
static const char *CN(id o) {
    if (!o) return "(nil)";
    return object_getClassName(o);
}
#define RECT(r) (r).origin.x, (r).origin.y, (r).size.width, (r).size.height
#define RFMT "%.1f,%.1f,%.1fx%.1f"
#define INSETS(i) (i).top, (i).left, (i).bottom, (i).right
#define IFMT "%.1f/%.1f/%.1f/%.1f"

static void after(double s, void (^b)(void)) {
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(s * NSEC_PER_SEC)), dispatch_get_main_queue(), b);
}
static UIColor *RGB(int r, int g, int b) { return [UIColor colorWithRed:r / 255.0 green:g / 255.0 blue:b / 255.0 alpha:1]; }
static UIFont *TS(UIFontTextStyle s) { return [UIFont preferredFontForTextStyle:s]; }
static UILabel *L(NSString *t, UIFont *f) {
    UILabel *l = [UILabel new];
    l.text = t;
    l.font = f ? f : TS(UIFontTextStyleBody);
    l.numberOfLines = 0;
    return l;
}
static UILabel *Cap(NSString *t) {
    UILabel *l = L(t, TS(UIFontTextStyleFootnote));
    l.textColor = [UIColor secondaryLabelColor];
    return l;
}
static void pin(UIView *v, CGFloat w, CGFloat h) {
    v.translatesAutoresizingMaskIntoConstraints = NO;
    NSMutableArray *c = [NSMutableArray array];
    if (w > 0) [c addObject:[v.widthAnchor constraintEqualToConstant:w]];
    if (h > 0) [c addObject:[v.heightAnchor constraintEqualToConstant:h]];
    [NSLayoutConstraint activateConstraints:c];
}
static UIView *Box(UIColor *c, CGFloat w, CGFloat h) {
    UIView *v = [UIView new];
    v.backgroundColor = c;
    pin(v, w, h);
    return v;
}
static UIStackView *HS(NSArray *views, CGFloat spacing) {
    UIStackView *s = [[UIStackView alloc] initWithArrangedSubviews:views];
    s.axis = UILayoutConstraintAxisHorizontal;
    s.spacing = spacing;
    s.alignment = UIStackViewAlignmentCenter;
    /* Absorb the row's spare width so arranged views keep their intrinsic size. */
    UIView *spacer = [UIView new];
    [spacer setContentHuggingPriority:1 forAxis:UILayoutConstraintAxisHorizontal];
    [s addArrangedSubview:spacer];
    return s;
}
static UIStackView *VS(NSArray *views, CGFloat spacing) {
    UIStackView *s = [[UIStackView alloc] initWithArrangedSubviews:views];
    s.axis = UILayoutConstraintAxisVertical;
    s.spacing = spacing;
    return s;
}
static UIView *Canvas(CGFloat h) { UIView *v = [UIView new]; pin(v, 328, h); return v; }
static UIImage *Sym(NSString *n, CGFloat size, NSInteger weight) {
    return [UIImage systemImageNamed:n withConfiguration:[UIImageSymbolConfiguration configurationWithPointSize:size weight:weight]];
}
static UIImage *Dot(CGFloat d, UIColor *c) {
    UIGraphicsImageRenderer *r = [[UIGraphicsImageRenderer alloc] initWithSize:CGSizeMake(d, d)];
    return [r imageWithActions:^(UIGraphicsImageRendererContext *ctx) {
        CGContextSetFillColorWithColor(ctx.CGContext, c.CGColor);
        CGContextFillEllipseInRect(ctx.CGContext, CGRectMake(0, 0, d, d));
    }];
}
static UIImage *Checker(CGFloat size, CGFloat cell) {
    UIGraphicsImageRenderer *r = [[UIGraphicsImageRenderer alloc] initWithSize:CGSizeMake(size, size)];
    return [r imageWithActions:^(UIGraphicsImageRendererContext *ctx) {
        for (int y = 0; y * cell < size; y++)
            for (int x = 0; x * cell < size; x++) {
                UIColor *c = [UIColor colorWithHue:(x + y) / 24.0 saturation:(x + y) % 2 ? 0.8 : 0.3 brightness:0.95 alpha:1];
                CGContextSetFillColorWithColor(ctx.CGContext, c.CGColor);
                CGContextFillRect(ctx.CGContext, CGRectMake(x * cell, y * cell, cell, cell));
            }
    }];
}
static void rgbOf(UIColor *c, UITraitCollection *tc, char *out, size_t n) {
    CGFloat r = -1, g = -1, b = -1, a = -1;
    [[c resolvedColorWithTraitCollection:tc] getRed:&r green:&g blue:&b alpha:&a];
    snprintf(out, n, "%d,%d,%d,%.2f", (int)(r * 255 + .5), (int)(g * 255 + .5), (int)(b * 255 + .5), a);
}

/* ------------------------------------------------------------------ */
@interface CTSPage : NSObject
@property(copy) NSString *name;
@property(copy) UIViewController * (^build)(void);
@property(copy) void (^setup)(UIViewController *root);
@property(copy) void (^teardown)(UIViewController *root);
@property double dwell;
@end
@implementation CTSPage
@end

@interface CTSRunner : NSObject
@property(strong) UIWindow *window;
@property(strong) UIWindow *overlay;
@property(strong) NSMutableArray *pages;
@property NSUInteger index, ran;
@property double stretch;
@property CGRect keyboard;
@property(copy) NSString *only;
+ (instancetype)shared;
- (void)tapView:(UIView *)v;
- (void)longPressView:(UIView *)v;
- (void)swipeFrom:(CGPoint)a to:(CGPoint)b inView:(UIView *)v ms:(int)ms;
@end

@interface CTSPageVC : UIViewController
@property(copy) NSString *pageName;
@property(copy) void (^builder)(CTSPageVC *vc, UIStackView *stack);
@property(strong) UIStackView *stack;
@property NSInteger statusStyle;
@property BOOL bare;
@end
@implementation CTSPageVC
- (void)viewDidLoad {
    [super viewDidLoad];
    self.view.backgroundColor = [UIColor systemBackgroundColor];
    if (self.bare) { if (self.builder) self.builder(self, nil); return; }
    self.stack = VS(@[], 10);
    self.stack.translatesAutoresizingMaskIntoConstraints = NO;
    [self.view addSubview:self.stack];
    UILayoutGuide *g = self.view.safeAreaLayoutGuide;
    [NSLayoutConstraint activateConstraints:@[
        [self.stack.topAnchor constraintEqualToAnchor:g.topAnchor constant:8],
        [self.stack.leadingAnchor constraintEqualToAnchor:g.leadingAnchor constant:16],
        [self.stack.trailingAnchor constraintEqualToAnchor:g.trailingAnchor constant:-16],
    ]];
    if (self.pageName) [self.stack addArrangedSubview:Cap([@"UIKitCTS · " stringByAppendingString:self.pageName])];
    if (self.builder) self.builder(self, self.stack);
}
- (NSInteger)preferredStatusBarStyle { return self.statusStyle; }
/* Popovers stay popovers on iPhone. */
- (NSInteger)adaptivePresentationStyleForPresentationController:(id)pc traitCollection:(id)tc { return UIModalPresentationNone; }
- (NSInteger)adaptivePresentationStyleForPresentationController:(id)pc { return UIModalPresentationNone; }
@end

static CTSPageVC *Page(NSString *name, void (^b)(CTSPageVC *vc, UIStackView *stack)) {
    CTSPageVC *vc = [CTSPageVC new];
    vc.pageName = name;
    vc.builder = b;
    return vc;
}

/* ---------- table data source used by several pages ---------- */
@interface CTSTable : UIViewController
@property(strong) UITableView *table;
@property NSInteger style;
@property(strong) NSArray *sections; /* @[ @[title, @[rows...], footer] ] */
@property BOOL index, settings, swipe, refresh;
@end
@implementation CTSTable
- (void)loadView {
    self.table = [[UITableView alloc] initWithFrame:CGRectMake(0, 0, 320, 480) style:self.style];
    self.table.dataSource = self;
    self.table.delegate = self;
    if (self.refresh) {
        UIRefreshControl *rc = [UIRefreshControl new];
        rc.attributedTitle = [[NSAttributedString alloc] initWithString:@"Refreshing…"];
        self.table.refreshControl = rc;
    }
    self.view = self.table;
}
- (NSInteger)numberOfSectionsInTableView:(UITableView *)tv { return (NSInteger)self.sections.count; }
- (NSInteger)tableView:(UITableView *)tv numberOfRowsInSection:(NSInteger)s { return (NSInteger)[self.sections[s][1] count]; }
- (NSString *)tableView:(UITableView *)tv titleForHeaderInSection:(NSInteger)s { return self.sections[s][0]; }
- (NSString *)tableView:(UITableView *)tv titleForFooterInSection:(NSInteger)s {
    NSArray *sec = self.sections[s];
    return sec.count > 2 ? sec[2] : nil;
}
- (NSArray *)sectionIndexTitlesForTableView:(UITableView *)tv {
    if (!self.index) return nil;
    NSMutableArray *a = [NSMutableArray array];
    for (NSArray *s in self.sections) [a addObject:s[0]];
    return a;
}
- (UITableViewCell *)tableView:(UITableView *)tv cellForRowAtIndexPath:(NSIndexPath *)ip {
    NSString *text = self.sections[ip.section][1][ip.row];
    NSInteger style = self.settings ? UITableViewCellStyleValue1 : (ip.row % 3 == 1 ? UITableViewCellStyleSubtitle : UITableViewCellStyleDefault);
    UITableViewCell *cell = [[UITableViewCell alloc] initWithStyle:style reuseIdentifier:nil];
    cell.textLabel.text = text;
    if (self.settings) {
        static NSString *icons[] = {@"airplane", @"wifi", @"antenna.radiowaves.left.and.right", @"bell.badge.fill",
                                    @"moon.fill", @"gear", @"hand.raised.fill", @"battery.100percent"};
        static int colors[][3] = {{255, 149, 0}, {0, 122, 255}, {52, 199, 89}, {255, 59, 48},
                                  {88, 86, 214}, {142, 142, 147}, {0, 122, 255}, {52, 199, 89}};
        int k = (int)((ip.section * 3 + ip.row) % 8);
        UIGraphicsImageRenderer *r = [[UIGraphicsImageRenderer alloc] initWithSize:CGSizeMake(29, 29)];
        UIImage *glyph = [Sym(icons[k], 15, UIImageSymbolWeightSemibold) imageWithTintColor:[UIColor whiteColor]
                                                                             renderingMode:UIImageRenderingModeAlwaysOriginal];
        UIColor *bg = RGB(colors[k][0], colors[k][1], colors[k][2]);
        cell.imageView.image = [r imageWithActions:^(UIGraphicsImageRendererContext *ctx) {
            [bg setFill];
            [[UIBezierPath bezierPathWithRoundedRect:CGRectMake(0, 0, 29, 29) cornerRadius:7] fill];
            CGSize s = glyph.size;
            [glyph drawInRect:CGRectMake((29 - s.width) / 2, (29 - s.height) / 2, s.width, s.height)];
        }];
        if (ip.row == 0) {
            UISwitch *sw = [UISwitch new];
            sw.on = ip.section == 0;
            cell.accessoryView = sw;
        } else {
            cell.detailTextLabel.text = ip.row == 1 ? @"Home-5G" : @"On";
            cell.accessoryType = UITableViewCellAccessoryDisclosureIndicator;
        }
    } else {
        cell.accessoryType = (NSInteger)(ip.row % 5);
        if (style == UITableViewCellStyleSubtitle) cell.detailTextLabel.text = @"Subtitle text in secondary label";
        if (ip.row % 4 == 2) cell.imageView.image = [UIImage systemImageNamed:@"folder.fill"];
    }
    return cell;
}
- (UISwipeActionsConfiguration *)tableView:(UITableView *)tv trailingSwipeActionsConfigurationForRowAtIndexPath:(NSIndexPath *)ip {
    if (!self.swipe) return nil;
    UIContextualAction *del = [UIContextualAction contextualActionWithStyle:UIContextualActionStyleDestructive title:@"Delete"
        handler:^(UIContextualAction *a, UIView *v, void (^done)(BOOL)) { done(NO); }];
    del.image = [UIImage systemImageNamed:@"trash"];
    UIContextualAction *flag = [UIContextualAction contextualActionWithStyle:UIContextualActionStyleNormal title:@"Flag"
        handler:^(UIContextualAction *a, UIView *v, void (^done)(BOOL)) { done(NO); }];
    flag.backgroundColor = [UIColor systemOrangeColor];
    UIContextualAction *more = [UIContextualAction contextualActionWithStyle:UIContextualActionStyleNormal title:@"More"
        handler:^(UIContextualAction *a, UIView *v, void (^done)(BOOL)) { done(NO); }];
    return [UISwipeActionsConfiguration configurationWithActions:@[ del, flag, more ]];
}
- (UISwipeActionsConfiguration *)tableView:(UITableView *)tv leadingSwipeActionsConfigurationForRowAtIndexPath:(NSIndexPath *)ip {
    if (!self.swipe) return nil;
    UIContextualAction *read = [UIContextualAction contextualActionWithStyle:UIContextualActionStyleNormal title:@"Unread"
        handler:^(UIContextualAction *a, UIView *v, void (^done)(BOOL)) { done(NO); }];
    read.backgroundColor = [UIColor systemBlueColor];
    return [UISwipeActionsConfiguration configurationWithActions:@[ read ]];
}
- (void)tableView:(UITableView *)tv didSelectRowAtIndexPath:(NSIndexPath *)ip {
    LOG("event table-select section=%ld row=%ld", (long)ip.section, (long)ip.row);
}
@end

static NSArray *Rows(NSString *prefix, int n) {
    NSMutableArray *a = [NSMutableArray array];
    for (int i = 0; i < n; i++) [a addObject:[NSString stringWithFormat:@"%@ %d", prefix, i + 1]];
    return a;
}
static NSArray *Alpha(void) {
    NSMutableArray *a = [NSMutableArray array];
    const char *names[] = {"Alice", "Anna", "Bob", "Bella", "Carl", "Clara", "Dan", "Dora", "Eve", "Emil"};
    for (int s = 0; s < 5; s++) {
        char t[2] = {(char)('A' + s), 0};
        [a addObject:@[ [NSString stringWithUTF8String:t],
                        @[ [NSString stringWithUTF8String:names[s * 2]], [NSString stringWithUTF8String:names[s * 2 + 1]],
                           [NSString stringWithFormat:@"%s Example", t] ] ]];
    }
    return a;
}
static NSArray *SettingsSections(void) {
    return @[ @[ @"Connectivity", @[ @"Airplane Mode", @"Wi-Fi", @"Cellular" ] ],
              @[ @"Notifications", @[ @"Allow Notifications", @"Sounds", @"Badges" ], @"Footer text explaining the section in a smaller font." ],
              @[ @"General", @[ @"Do Not Disturb", @"About" ] ] ];
}

/* ---------- picker / collection / context menu / scroll delegates ---------- */
@interface CTSPickerDS : NSObject
@end
@implementation CTSPickerDS
- (NSInteger)numberOfComponentsInPickerView:(id)p { return 2; }
- (NSInteger)pickerView:(id)p numberOfRowsInComponent:(NSInteger)c { return c ? 60 : 24; }
- (NSString *)pickerView:(id)p titleForRow:(NSInteger)r forComponent:(NSInteger)c {
    return c ? [NSString stringWithFormat:@"%02ld min", (long)r] : [NSString stringWithFormat:@"%ld hours", (long)r];
}
@end

@interface CTSCollection : UIViewController
@property(strong) UICollectionView *cv;
@property(strong) UICollectionViewCellRegistration *reg;
@end
@implementation CTSCollection
- (void)loadView {
    UICollectionLayoutListConfiguration *cfg = [[UICollectionLayoutListConfiguration alloc] initWithAppearance:UICollectionLayoutListAppearanceInsetGrouped];
    cfg.headerMode = 0;
    UICollectionViewCompositionalLayout *layout = [UICollectionViewCompositionalLayout layoutWithListConfiguration:cfg];
    self.cv = [[UICollectionView alloc] initWithFrame:CGRectMake(0, 0, 320, 480) collectionViewLayout:layout];
    self.reg = [UICollectionViewCellRegistration registrationWithCellClass:[UICollectionViewListCell class]
        configurationHandler:^(UICollectionViewListCell *cell, NSIndexPath *ip, NSString *item) {
            UIListContentConfiguration *c = ip.item % 2 ? [UIListContentConfiguration subtitleCellConfiguration] : [cell defaultContentConfiguration];
            c.text = item;
            if (ip.item % 2) c.secondaryText = @"Secondary text";
            c.image = [UIImage systemImageNamed:ip.item % 3 ? @"doc.text" : @"star.fill"];
            cell.contentConfiguration = c;
            if (ip.item % 3 == 0) cell.accessories = @[ [UICellAccessoryDisclosureIndicator new] ];
            else if (ip.item % 3 == 1) cell.accessories = @[ [UICellAccessoryCheckmark new] ];
            else cell.accessories = @[ [[UICellAccessoryLabel alloc] initWithText:@"Label"], [UICellAccessoryDisclosureIndicator new] ];
        }];
    self.cv.dataSource = self;
    self.view = self.cv;
}
- (NSInteger)numberOfSectionsInCollectionView:(id)cv { return 3; }
- (NSInteger)collectionView:(id)cv numberOfItemsInSection:(NSInteger)s { return s == 0 ? 3 : 4; }
- (id)collectionView:(UICollectionView *)cv cellForItemAtIndexPath:(NSIndexPath *)ip {
    return [cv dequeueConfiguredReusableCellWithRegistration:self.reg forIndexPath:ip
                                                        item:[NSString stringWithFormat:@"Item %ld.%ld", (long)ip.section, (long)ip.item]];
}
@end

@interface CTSMenuDelegate : NSObject
@end
static UIMenu *DemoMenu(NSString *title) {
    UIAction *copy = [UIAction actionWithTitle:@"Copy" image:[UIImage systemImageNamed:@"doc.on.doc"] identifier:nil handler:^(UIAction *a) {}];
    UIAction *share = [UIAction actionWithTitle:@"Share" image:[UIImage systemImageNamed:@"square.and.arrow.up"] identifier:nil handler:^(UIAction *a) {}];
    UIAction *fav = [UIAction actionWithTitle:@"Favorite" image:[UIImage systemImageNamed:@"star"] identifier:nil handler:^(UIAction *a) {}];
    fav.state = UIMenuElementStateOn;
    fav.subtitle = @"Shown in Favorites";
    UIAction *dis = [UIAction actionWithTitle:@"Disabled" image:nil identifier:nil handler:^(UIAction *a) {}];
    dis.attributes = UIMenuElementAttributesDisabled;
    UIAction *del = [UIAction actionWithTitle:@"Delete" image:[UIImage systemImageNamed:@"trash"] identifier:nil handler:^(UIAction *a) {}];
    del.attributes = UIMenuElementAttributesDestructive;
    UIMenu *inl = [UIMenu menuWithTitle:@"" image:nil identifier:nil options:UIMenuOptionsDisplayInline children:@[ copy, share ]];
    UIMenu *sub = [UIMenu menuWithTitle:@"Sort By" image:[UIImage systemImageNamed:@"arrow.up.arrow.down"] identifier:nil options:0
                               children:@[ [UIAction actionWithTitle:@"Name" image:nil identifier:nil handler:^(UIAction *a) {}],
                                           [UIAction actionWithTitle:@"Date" image:nil identifier:nil handler:^(UIAction *a) {}] ]];
    return [UIMenu menuWithTitle:title children:@[ inl, fav, sub, dis, del ]];
}
@implementation CTSMenuDelegate
- (UIContextMenuConfiguration *)contextMenuInteraction:(id)i configurationForMenuAtLocation:(CGPoint)p {
    LOG("event contextmenu-config x=%.1f y=%.1f", p.x, p.y);
    return [UIContextMenuConfiguration configurationWithIdentifier:nil previewProvider:nil
                                                    actionProvider:^UIMenu *(NSArray *s) { return DemoMenu(@""); }];
}
@end

@interface CTSZoom : NSObject
@property(strong) UIView *target;
@end
@implementation CTSZoom
- (UIView *)viewForZoomingInScrollView:(id)sv { return self.target; }
@end

/* ------------------------------------------------------------------ */
@implementation CTSRunner
+ (instancetype)shared {
    static CTSRunner *r;
    if (!r) r = [CTSRunner new];
    return r;
}
- (CGPoint)windowPoint:(CGPoint)p inView:(UIView *)v { return v ? [v convertPoint:p toView:nil] : p; }
- (void)tapView:(UIView *)v {
    CGRect b = v.bounds;
    CGPoint p = [self windowPoint:CGPointMake(b.size.width / 2, b.size.height / 2) inView:v];
    LOG("touch tap %.1f %.1f", p.x, p.y);
}
- (void)longPressView:(UIView *)v {
    CGRect b = v.bounds;
    CGPoint p = [self windowPoint:CGPointMake(b.size.width / 2, b.size.height / 2) inView:v];
    LOG("touch swipe %.1f %.1f %.1f %.1f 1100", p.x, p.y, p.x + 0.5, p.y + 0.5);
}
- (void)swipeFrom:(CGPoint)a to:(CGPoint)b inView:(UIView *)v ms:(int)ms {
    a = [self windowPoint:a inView:v];
    b = [self windowPoint:b inView:v];
    LOG("touch swipe %.1f %.1f %.1f %.1f %d", a.x, a.y, b.x, b.y, ms);
}
- (void)text:(const char *)utf8 {
    char hex[256] = {0};
    for (size_t i = 0; utf8[i] && i < 120; i++) snprintf(hex + 2 * i, 3, "%02x", (unsigned char)utf8[i]);
    LOG("text %s", hex);
}
- (BOOL)selected:(NSString *)name {
    if (!self.only.length) return YES;
    NSString *wrapped = [NSString stringWithFormat:@",%@,", self.only];
    return [wrapped rangeOfString:[NSString stringWithFormat:@",%@,", name]].length > 0;
}
- (void)add:(NSString *)name dwell:(double)dwell build:(UIViewController * (^)(void))b setup:(void (^)(UIViewController *))s {
    CTSPage *p = [CTSPage new];
    p.name = name;
    p.build = b;
    p.setup = s;
    p.dwell = dwell;
    if ([self selected:name]) [self.pages addObject:p];
}
- (void)describeWindows:(NSString *)name {
    UIWindowScene *scene = self.window.windowScene;
    int i = 0;
    for (UIWindow *w in scene.windows) {
        LOG("info %s window%d class=%s level=%.0f frame=" RFMT " hidden=%d key=%d root=%s", name.UTF8String, i++, CN(w),
            w.windowLevel, RECT(w.frame), w.hidden, w.keyWindow, CN(w.rootViewController));
    }
    UIViewController *root = self.window.rootViewController;
    UIViewController *top = root;
    while (top.presentedViewController) top = top.presentedViewController;
    if (top != root) {
        UIView *pv = top.view;
        CGRect f = [pv convertRect:pv.bounds toView:nil];
        LOG("info %s presented class=%s frame=" RFMT " pcClass=%s container=%s", name.UTF8String, CN(top), RECT(f),
            CN(top.presentationController), CN(top.presentationController.containerView));
    }
    if (self.keyboard.size.height > 0)
        LOG("info %s keyboard frame=" RFMT, name.UTF8String, RECT(self.keyboard));
    LOG("info %s root=%s safe=" IFMT, name.UTF8String, CN(root), INSETS(root.view.safeAreaInsets));
    const char *dump = getenv("UIKITCTS_LAYERDUMP");
    if (dump && (!strcmp(dump, "all") || strstr(dump, name.UTF8String)))
        for (UIWindow *w in scene.windows) dumpLayer(w.layer, 0, name.UTF8String);
}
static void dumpLayer(CALayer *l, int depth, const char *page) {
    if (depth > 40) return;
    CGRect f = [l convertRect:l.bounds toLayer:nil];
    id filters = l.filters, bg = l.backgroundFilters;
    BOOL interesting = l.shadowOpacity > 0 || [filters count] || [bg count] || l.compositingFilter || l.mask;
    if (interesting)
        LOG("info %s layer d=%d %s delegate=%s frame=" RFMT " opacity=%.2f shadow=%.3f/r%.1f/off%.1f,%.1f path=%d color=%s "
            "filters=%s bg=%s comp=%s mask=%s radius=%.1f clips=%d", page, depth, CN(l), CN(l.delegate), RECT(f), l.opacity,
            l.shadowOpacity, l.shadowRadius, l.shadowOffset.width, l.shadowOffset.height, l.shadowPath != NULL,
            S((__bridge id)l.shadowColor), S(filters), S(bg), S(l.compositingFilter), CN(l.mask), l.cornerRadius, l.masksToBounds);
    if (interesting) {
        for (id f in (NSArray *)filters) {
            id mat = [f respondsToSelector:@selector(valueForKey:)] ? [f valueForKey:@"inputColorMatrix"] : nil;
            if (mat) LOG("info %s layer-filter d=%d %s matrix=%s", page, depth, S(f), S(mat));
        }
        if (l.contents) {
            CGRect cc = l.contentsCenter;
            LOG("info %s layer-contents d=%d %s center=" RFMT " scale=%.1f gravity=%s", page, depth, CN(l.contents), RECT(cc),
                l.contentsScale, S(l.contentsGravity));
        }
    }
    for (CALayer *c in l.sublayers) dumpLayer(c, depth + 1, page);
}
- (void)selfShot:(NSString *)name {
    if (!getenv("UIKITCTS_SELFSHOT")) return;
    CGRect b = self.window.bounds;
    UIGraphicsImageRenderer *r = [[UIGraphicsImageRenderer alloc] initWithSize:b.size];
    UIImage *img = [r imageWithActions:^(UIGraphicsImageRendererContext *ctx) {
        for (UIWindow *w in self.window.windowScene.windows)
            if (!w.hidden) [w drawViewHierarchyInRect:w.frame afterScreenUpdates:NO];
    }];
    NSString *dir = [NSHomeDirectory() stringByAppendingPathComponent:@"Documents"];
    NSString *path = [dir stringByAppendingPathComponent:[name stringByAppendingString:@".png"]];
    BOOL ok = [UIImagePNGRepresentation(img) writeToFile:path atomically:NO];
    LOG("info %s selfshot=%d", name.UTF8String, ok);
}
- (void)runFrom:(NSUInteger)i {
    if (i >= self.pages.count) {
        LOG("done pages=%lu", (unsigned long)self.ran);
        if (!getenv("UIKITCTS_STAY")) after(0.5, ^{ exit(0); });
        return;
    }
    CTSPage *p = self.pages[i];
    self.index = i;
    self.keyboard = CGRectZero;
    LOG("page %lu %s begin", (unsigned long)i, p.name.UTF8String);
    UIViewController *vc = nil;
    @try {
        vc = p.build();
        self.window.rootViewController = vc;
    } @catch (NSException *e) {
        LOG("exception page=%s phase=build name=%s reason=%s", p.name.UTF8String, S(e.name), S(e.reason));
    }
    double dwell = (p.dwell > 0 ? p.dwell : 2.2) * self.stretch;
    after(0.7 * self.stretch, ^{
        @try {
            if (p.setup) p.setup(vc);
        } @catch (NSException *e) {
            LOG("exception page=%s phase=setup name=%s reason=%s", p.name.UTF8String, S(e.name), S(e.reason));
        }
    });
    after(0.7 * self.stretch + dwell, ^{
        [self describeWindows:p.name];
        LOG("shot %s", p.name.UTF8String);
        self.ran++;
        after(0.6, ^{
            [self selfShot:p.name];
            [self.window endEditing:YES];
            self.overlay.hidden = YES;
            self.overlay = nil;
            self.window.overrideUserInterfaceStyle = UIUserInterfaceStyleUnspecified;
            UIViewController *root = self.window.rootViewController;
            if (root.presentedViewController) [root dismissViewControllerAnimated:NO completion:nil];
            after(0.35, ^{ [self runFrom:i + 1]; });
        });
    });
}
@end

/* ------------------------------------------------------------------ */
static void reportScreen(void) {
    CTSRunner *r = [CTSRunner shared];
    UIScreen *s = [UIScreen mainScreen];
    UIWindowScene *ws = r.window.windowScene;
    UITraitCollection *tc = r.window.traitCollection;
    UIDevice *d = [UIDevice currentDevice];
    LOG("info screen mainScreen.bounds=" RFMT " scale=%.2f nativeBounds=" RFMT " nativeScale=%.2f maxFPS=%ld",
        RECT(s.bounds), s.scale, RECT(s.nativeBounds), s.nativeScale, (long)s.maximumFramesPerSecond);
    LOG("info screen coordinateSpace=" RFMT " fixed=" RFMT, RECT(s.coordinateSpace.bounds), RECT(s.fixedCoordinateSpace.bounds));
    LOG("info screen window.frame=" RFMT " window.screen=%d safe=" IFMT, RECT(r.window.frame), r.window.screen == s,
        INSETS(r.window.safeAreaInsets));
    if (ws) {
        LOG("info screen scene.coordinateSpace=" RFMT " orientation=%ld screenMatch=%d statusBar=" RFMT " sbHidden=%d",
            RECT(ws.coordinateSpace.bounds), (long)ws.interfaceOrientation, ws.screen == s,
            RECT(ws.statusBarManager.statusBarFrame), ws.statusBarManager.statusBarHidden);
        if ([ws respondsToSelector:@selector(effectiveGeometry)])
            LOG("info screen effectiveGeometry=%s orientation=%ld", CN(ws.effectiveGeometry), (long)ws.effectiveGeometry.interfaceOrientation);
    }
    UIApplication *app = [UIApplication sharedApplication];
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    LOG("info screen app.statusBarFrame=" RFMT " app.keyWindow=%d app.windows=%lu orientation=%ld", RECT(app.statusBarFrame),
        app.keyWindow == r.window, (unsigned long)app.windows.count, (long)app.statusBarOrientation);
#pragma clang diagnostic pop
    LOG("info screen trait style=%ld hsc=%ld vsc=%ld idiom=%ld displayScale=%.1f gamut=%ld size=%s force=%ld contrast=%ld legibility=%ld",
        (long)tc.userInterfaceStyle, (long)tc.horizontalSizeClass, (long)tc.verticalSizeClass, (long)tc.userInterfaceIdiom,
        tc.displayScale, (long)tc.displayGamut, S(tc.preferredContentSizeCategory), (long)tc.forceTouchCapability,
        (long)tc.accessibilityContrast, (long)tc.legibilityWeight);
    LOG("info screen device model=%s system=%s %s idiom=%ld name=%s", S(d.model), S(d.systemName), S(d.systemVersion),
        (long)d.userInterfaceIdiom, S(d.name));
    {
        const char *keys[] = {"DeviceName", "DeviceClass", "DeviceClassNumber", "ProductType", "marketing-name", "UserAssignedDeviceName",
                              "main-screen-width", "main-screen-height", "main-screen-scale", "ArtworkTraits"};
        for (int i = 0; i < 10; i++) {
            id v = (__bridge_transfer id)MGCopyAnswer((__bridge CFTypeRef)[NSString stringWithUTF8String:keys[i]], NULL);
            LOG("info screen MGCopyAnswer %s=%s (%s)", keys[i], S(v), CN(v));
        }
    }
    NSDictionary *info = [[NSBundle mainBundle] infoDictionary];
    LOG("info screen plist scenes=%d launchScreen=%d launchStoryboard=%s", info[@"UIApplicationSceneManifest"] != nil,
        info[@"UILaunchScreen"] != nil, S(info[@"UILaunchStoryboardName"]));
}

static UIView *Swatch(NSString *name, UIColor *c) {
    UIView *sw = Box(c, 28, 28);
    sw.layer.cornerRadius = 6;
    sw.layer.borderWidth = 0.5;
    sw.layer.borderColor = [UIColor separatorColor].CGColor;
    UILabel *l = L(name, TS(UIFontTextStyleFootnote));
    return HS(@[ sw, l ], 8);
}

static void addPages(CTSRunner *r) {
    /* ---- screen geometry + safe area ---- */
    [r add:@"screen" dwell:2.5 build:^UIViewController * {
        CTSPageVC *vc = Page(@"screen", nil);
        vc.bare = YES;
        vc.builder = ^(CTSPageVC *v, UIStackView *unused) {
            UIView *root = v.view;
            root.backgroundColor = [UIColor systemRedColor];
            UIView *safe = [UIView new];
            safe.backgroundColor = [UIColor systemGreenColor];
            safe.translatesAutoresizingMaskIntoConstraints = NO;
            [root addSubview:safe];
            UILayoutGuide *g = root.safeAreaLayoutGuide;
            [NSLayoutConstraint activateConstraints:@[
                [safe.topAnchor constraintEqualToAnchor:g.topAnchor], [safe.bottomAnchor constraintEqualToAnchor:g.bottomAnchor],
                [safe.leadingAnchor constraintEqualToAnchor:g.leadingAnchor], [safe.trailingAnchor constraintEqualToAnchor:g.trailingAnchor],
            ]];
            UIView *inner = [UIView new];
            inner.backgroundColor = [UIColor systemBackgroundColor];
            inner.translatesAutoresizingMaskIntoConstraints = NO;
            [safe addSubview:inner];
            [NSLayoutConstraint activateConstraints:@[
                [inner.topAnchor constraintEqualToAnchor:safe.topAnchor constant:4],
                [inner.bottomAnchor constraintEqualToAnchor:safe.bottomAnchor constant:-4],
                [inner.leadingAnchor constraintEqualToAnchor:safe.leadingAnchor constant:4],
                [inner.trailingAnchor constraintEqualToAnchor:safe.trailingAnchor constant:-4],
            ]];
            UIScreen *s = [UIScreen mainScreen];
            UILabel *l = L([NSString stringWithFormat:@"Red = outside safe area\nGreen = safe area edge\n\nscreen %.0fx%.0f @%.0fx\nnative %.0fx%.0f\nwindow %.0fx%.0f",
                                                      s.bounds.size.width, s.bounds.size.height, s.scale, s.nativeBounds.size.width,
                                                      s.nativeBounds.size.height, root.bounds.size.width, root.bounds.size.height],
                           [UIFont monospacedSystemFontOfSize:15 weight:UIFontWeightRegular]);
            l.translatesAutoresizingMaskIntoConstraints = NO;
            [inner addSubview:l];
            [NSLayoutConstraint activateConstraints:@[
                [l.topAnchor constraintEqualToAnchor:inner.topAnchor constant:16],
                [l.leadingAnchor constraintEqualToAnchor:inner.leadingAnchor constant:16],
                [l.trailingAnchor constraintEqualToAnchor:inner.trailingAnchor constant:-16],
            ]];
            /* 100pt ruler squares at each corner of the safe area */
            for (int k = 0; k < 4; k++) {
                UIView *sq = Box([UIColor colorWithHue:k / 4.0 saturation:0.7 brightness:0.9 alpha:1], 50, 50);
                [inner addSubview:sq];
                [NSLayoutConstraint activateConstraints:@[
                    k & 1 ? [sq.trailingAnchor constraintEqualToAnchor:inner.trailingAnchor] : [sq.leadingAnchor constraintEqualToAnchor:inner.leadingAnchor],
                    k & 2 ? [sq.bottomAnchor constraintEqualToAnchor:inner.bottomAnchor] : [sq.topAnchor constraintEqualToAnchor:inner.topAnchor constant:200],
                ]];
            }
        };
        return vc;
    } setup:^(UIViewController *vc) {
        reportScreen();
        LOG("info screen rootView=" RFMT " safe=" IFMT, RECT(vc.view.frame), INSETS(vc.view.safeAreaInsets));
        for (UIView *v in vc.view.subviews)
            for (UIView *w in v.subviews)
                for (UIView *x in w.subviews)
                    if ([x isKindOfClass:[UILabel class]])
                        LOG("info screen labelContentsScale=%.2f windowScale=%.2f traitScale=%.1f", x.layer.contentsScale,
                            x.window.screen.scale, x.traitCollection.displayScale);
    }];

    /* ---- alerts ---- */
    void (^alert)(UIViewController *, BOOL) = ^(UIViewController *vc, BOOL sheet) {
        UIAlertController *a = [UIAlertController alertControllerWithTitle:sheet ? @"Action Sheet Title" : @"Alert Title"
            message:@"This is the message text explaining what happens next." preferredStyle:sheet ? UIAlertControllerStyleActionSheet : UIAlertControllerStyleAlert];
        UIAlertAction *ok = [UIAlertAction actionWithTitle:@"Continue" style:UIAlertActionStyleDefault handler:nil];
        [a addAction:ok];
        if (sheet) {
            [a addAction:[UIAlertAction actionWithTitle:@"Save Draft" style:UIAlertActionStyleDefault handler:nil]];
            [a addAction:[UIAlertAction actionWithTitle:@"Delete" style:UIAlertActionStyleDestructive handler:nil]];
        } else {
            [a addTextFieldWithConfigurationHandler:^(UITextField *tf) { tf.placeholder = @"Name"; }];
            a.preferredAction = ok;
        }
        [a addAction:[UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel handler:nil]];
        [vc presentViewController:a animated:YES completion:^{ LOG("event presented %s", sheet ? "actionsheet" : "alert"); }];
    };
    UIViewController * (^plainPage)(NSString *) = ^UIViewController *(NSString *name) {
        return Page(name, ^(CTSPageVC *vc, UIStackView *st) {
            [st addArrangedSubview:L(@"Background content behind the presentation. The dimming view should cover all of it.", nil)];
            [st addArrangedSubview:Box([UIColor systemTealColor], 328, 120)];
            [st addArrangedSubview:Box([UIColor systemOrangeColor], 328, 120)];
        });
    };
    [r add:@"alert" dwell:2.2 build:^{ return plainPage(@"alert"); } setup:^(UIViewController *vc) { alert(vc, NO); }];
    [r add:@"actionsheet" dwell:2.2 build:^{ return plainPage(@"actionsheet"); } setup:^(UIViewController *vc) { alert(vc, YES); }];
    [r add:@"alert-dark" dwell:2.2 build:^{ return plainPage(@"alert-dark"); } setup:^(UIViewController *vc) {
        r.window.overrideUserInterfaceStyle = UIUserInterfaceStyleDark;
        alert(vc, NO);
    }];

    /* ---- popover ---- */
    [r add:@"popover" dwell:2.2 build:^UIViewController * {
        return Page(@"popover", ^(CTSPageVC *vc, UIStackView *st) {
            UIButtonConfiguration *c = [UIButtonConfiguration filledButtonConfiguration];
            c.title = @"Popover source";
            UIButton *b = [UIButton buttonWithConfiguration:c primaryAction:nil];
            b.tag = 7;
            [st addArrangedSubview:b];
            [st addArrangedSubview:L(@"A popover with an arrow should point at the button (delegate returns .none).", nil)];
        });
    } setup:^(UIViewController *vc) {
        UIView *src = nil;
        for (UIView *v in ((CTSPageVC *)vc).stack.subviews) if (v.tag == 7) src = v;
        CTSPageVC *pop = Page(nil, ^(CTSPageVC *p, UIStackView *st) {
            [st addArrangedSubview:L(@"Popover content", TS(UIFontTextStyleHeadline))];
            [st addArrangedSubview:L(@"240 × 140 preferred size", TS(UIFontTextStyleSubheadline))];
        });
        pop.modalPresentationStyle = UIModalPresentationPopover;
        pop.preferredContentSize = CGSizeMake(240, 140);
        pop.popoverPresentationController.sourceView = src;
        pop.popoverPresentationController.sourceRect = src.bounds;
        pop.popoverPresentationController.delegate = vc;
        [vc presentViewController:pop animated:YES completion:nil];
    }];

    /* ---- menus ---- */
    [r add:@"contextmenu" dwell:2.8 build:^UIViewController * {
        return Page(@"contextmenu", ^(CTSPageVC *vc, UIStackView *st) {
            [st addArrangedSubview:L(@"Long-press the card: preview lifts, background blurs, menu appears.", nil)];
            UIView *card = Box([UIColor systemIndigoColor], 328, 160);
            card.layer.cornerRadius = 16;
            card.tag = 9;
            UILabel *t = L(@"Context Menu Card", TS(UIFontTextStyleTitle2));
            t.textColor = [UIColor whiteColor];
            t.frame = CGRectMake(16, 16, 296, 40);
            [card addSubview:t];
            static CTSMenuDelegate *del;
            del = [CTSMenuDelegate new];
            [card addInteraction:[[UIContextMenuInteraction alloc] initWithDelegate:del]];
            [st addArrangedSubview:card];
        });
    } setup:^(UIViewController *vc) {
        for (UIView *v in ((CTSPageVC *)vc).stack.subviews) if (v.tag == 9) [r longPressView:v];
    }];
    [r add:@"buttonmenu" dwell:2.2 build:^UIViewController * {
        return Page(@"buttonmenu", ^(CTSPageVC *vc, UIStackView *st) {
            UIButtonConfiguration *c = [UIButtonConfiguration grayButtonConfiguration];
            c.title = @"Options";
            c.image = [UIImage systemImageNamed:@"chevron.up.chevron.down"];
            c.imagePlacement = 8; /* trailing */
            c.imagePadding = 6;
            UIButton *b = [UIButton buttonWithConfiguration:c primaryAction:nil];
            b.menu = DemoMenu(@"Button Menu");
            b.showsMenuAsPrimaryAction = YES;
            b.tag = 9;
            [st addArrangedSubview:HS(@[ b ], 0)];
            [st addArrangedSubview:L(@"Tap opens a pull-down menu anchored to the button.", nil)];
        });
    } setup:^(UIViewController *vc) {
        for (UIView *v in ((CTSPageVC *)vc).stack.subviews)
            for (UIView *w in v.subviews) if (w.tag == 9) [r tapView:w];
    }];
    [r add:@"barmenu" dwell:2.2 build:^UIViewController * {
        CTSPageVC *p = Page(@"barmenu", ^(CTSPageVC *vc, UIStackView *st) {
            [st addArrangedSubview:L(@"Navigation bar item with a menu (tap the ellipsis).", nil)];
        });
        p.title = @"Bar Menu";
        p.navigationItem.rightBarButtonItem = [[UIBarButtonItem alloc] initWithImage:[UIImage systemImageNamed:@"ellipsis.circle"] menu:DemoMenu(@"")];
        return [[UINavigationController alloc] initWithRootViewController:p];
    } setup:^(UIViewController *nav) {
        UINavigationController *n = (UINavigationController *)nav;
        CGRect b = n.navigationBar.bounds;
        [r swipeFrom:CGPointMake(b.size.width - 30, b.size.height / 2) to:CGPointMake(b.size.width - 30, b.size.height / 2)
              inView:n.navigationBar ms:30];
    }];

    /* ---- presentations ---- */
    CTSPageVC * (^sheetContent)(NSString *) = ^CTSPageVC *(NSString *t) {
        return Page(nil, ^(CTSPageVC *vc, UIStackView *st) {
            [st addArrangedSubview:L(t, TS(UIFontTextStyleTitle2))];
            [st addArrangedSubview:L(@"Sheet content. Rounded top corners, grabber, presenter scaled behind (page sheet).", nil)];
            [st addArrangedSubview:Box([UIColor systemPinkColor], 328, 60)];
        });
    };
    [r add:@"sheet-detents" dwell:2.2 build:^{ return plainPage(@"sheet-detents"); } setup:^(UIViewController *vc) {
        CTSPageVC *s = sheetContent(@"Medium detent");
        UISheetPresentationController *sp = s.sheetPresentationController;
        sp.detents = @[ [UISheetPresentationControllerDetent mediumDetent], [UISheetPresentationControllerDetent largeDetent] ];
        sp.prefersGrabberVisible = YES;
        sp.preferredCornerRadius = 24;
        [vc presentViewController:s animated:YES completion:nil];
    }];
    [r add:@"sheet-page" dwell:2.2 build:^{ return plainPage(@"sheet-page"); } setup:^(UIViewController *vc) {
        [vc presentViewController:sheetContent(@"Page sheet (automatic)") animated:YES completion:nil];
    }];
    [r add:@"fullscreen" dwell:2.2 build:^{ return plainPage(@"fullscreen"); } setup:^(UIViewController *vc) {
        CTSPageVC *s = sheetContent(@"Full screen modal");
        s.view.backgroundColor = [UIColor systemYellowColor];
        s.modalPresentationStyle = UIModalPresentationFullScreen;
        [vc presentViewController:s animated:YES completion:nil];
    }];
    /* ---- navigation ---- */
    UINavigationController * (^largeNav)(NSString *) = ^UINavigationController *(NSString *name) {
        CTSTable *t = [CTSTable new];
        t.style = UITableViewStyleInsetGrouped;
        t.sections = SettingsSections();
        t.settings = YES;
        t.title = @"Large Title";
        UISearchController *sc = [[UISearchController alloc] initWithSearchResultsController:nil];
        sc.searchBar.placeholder = @"Search";
        t.navigationItem.searchController = sc;
        t.navigationItem.hidesSearchBarWhenScrolling = NO;
        t.navigationItem.rightBarButtonItems = @[ [[UIBarButtonItem alloc] initWithBarButtonSystemItem:UIBarButtonSystemItemAdd target:nil action:nil],
                                                   [[UIBarButtonItem alloc] initWithImage:[UIImage systemImageNamed:@"ellipsis.circle"] menu:DemoMenu(@"")] ];
        t.navigationItem.leftBarButtonItem = [[UIBarButtonItem alloc] initWithBarButtonSystemItem:UIBarButtonSystemItemEdit target:nil action:nil];
        UINavigationController *n = [[UINavigationController alloc] initWithRootViewController:t];
        n.navigationBar.prefersLargeTitles = YES;
        return n;
    };
    [r add:@"nav-large" dwell:2.2 build:^{ return largeNav(@"nav-large"); } setup:nil];
    [r add:@"nav-push" dwell:2.2 build:^{ return largeNav(@"nav-push"); } setup:^(UIViewController *nav) {
        CTSPageVC *d = Page(@"nav-push", ^(CTSPageVC *vc, UIStackView *st) {
            [st addArrangedSubview:L(@"Pushed detail: inline title, back chevron + previous title.", nil)];
        });
        d.title = @"Detail";
        d.navigationItem.largeTitleDisplayMode = UINavigationItemLargeTitleDisplayModeNever;
        [(UINavigationController *)nav pushViewController:d animated:YES];
    }];
    [r add:@"nav-search-active" dwell:2.2 build:^{ return largeNav(@"nav-search-active"); } setup:^(UIViewController *nav) {
        UIViewController *top = ((UINavigationController *)nav).viewControllers.firstObject;
        [top.navigationItem.searchController.searchBar becomeFirstResponder];
    }];
    [r add:@"tabbar" dwell:2.2 build:^UIViewController * {
        UITabBarController *tb = [UITabBarController new];
        NSString *names[] = {@"Home", @"Search", @"Inbox", @"Profile"};
        NSString *icons[] = {@"house", @"magnifyingglass", @"tray", @"person.crop.circle"};
        NSMutableArray *vcs = [NSMutableArray array];
        for (int i = 0; i < 4; i++) {
            CTSTable *t = [CTSTable new];
            t.style = UITableViewStylePlain;
            t.sections = @[ @[ names[i], Rows(names[i], 14) ] ];
            t.title = names[i];
            UINavigationController *n = [[UINavigationController alloc] initWithRootViewController:t];
            n.navigationBar.prefersLargeTitles = YES;
            n.tabBarItem = [[UITabBarItem alloc] initWithTitle:names[i] image:[UIImage systemImageNamed:icons[i]]
                                                 selectedImage:[UIImage systemImageNamed:[icons[i] stringByAppendingString:@".fill"]]];
            if (i == 2) n.tabBarItem.badgeValue = @"3";
            [vcs addObject:n];
        }
        tb.viewControllers = vcs;
        return tb;
    } setup:nil];
    [r add:@"toolbar" dwell:2.2 build:^UIViewController * {
        CTSTable *t = [CTSTable new];
        t.style = UITableViewStylePlain;
        t.sections = @[ @[ @"Mail", Rows(@"Message", 12) ] ];
        t.title = @"Inbox";
        t.toolbarItems = @[ [[UIBarButtonItem alloc] initWithBarButtonSystemItem:UIBarButtonSystemItemTrash target:nil action:nil],
                            [[UIBarButtonItem alloc] initWithBarButtonSystemItem:UIBarButtonSystemItemFlexibleSpace target:nil action:nil],
                            [[UIBarButtonItem alloc] initWithTitle:@"Updated Just Now" style:UIBarButtonItemStylePlain target:nil action:nil],
                            [[UIBarButtonItem alloc] initWithBarButtonSystemItem:UIBarButtonSystemItemFlexibleSpace target:nil action:nil],
                            [[UIBarButtonItem alloc] initWithBarButtonSystemItem:UIBarButtonSystemItemCompose target:nil action:nil] ];
        UINavigationController *n = [[UINavigationController alloc] initWithRootViewController:t];
        n.toolbarHidden = NO;
        return n;
    } setup:nil];

    /* ---- controls ---- */
    [r add:@"controls" dwell:2.2 build:^UIViewController * {
        return Page(@"controls", ^(CTSPageVC *vc, UIStackView *st) {
            UISegmentedControl *seg = [[UISegmentedControl alloc] initWithItems:@[ @"First", @"Second", @"Third" ]];
            seg.selectedSegmentIndex = 1;
            [st addArrangedSubview:seg];
            UISwitch *on = [UISwitch new];
            on.on = YES;
            UISwitch *off = [UISwitch new];
            UIStepper *step = [UIStepper new];
            step.value = 3;
            [st addArrangedSubview:HS(@[ Cap(@"UISwitch"), on, off, Cap(@"UIStepper"), step ], 10)];
            UISlider *sl = [UISlider new];
            sl.value = 0.4f;
            sl.minimumValueImage = [UIImage systemImageNamed:@"speaker.fill"];
            sl.maximumValueImage = [UIImage systemImageNamed:@"speaker.wave.3.fill"];
            [st addArrangedSubview:sl];
            UIPageControl *pc = [UIPageControl new];
            pc.numberOfPages = 5;
            pc.currentPage = 2;
            pc.pageIndicatorTintColor = [UIColor systemGray3Color];
            pc.currentPageIndicatorTintColor = [UIColor labelColor];
            [st addArrangedSubview:pc];
            UIProgressView *p1 = [[UIProgressView alloc] initWithProgressViewStyle:UIProgressViewStyleDefault];
            p1.progress = 0.6f;
            UIProgressView *p2 = [[UIProgressView alloc] initWithProgressViewStyle:UIProgressViewStyleBar];
            p2.progress = 0.3f;
            [st addArrangedSubview:p1];
            [st addArrangedSubview:p2];
            UIActivityIndicatorView *a1 = [[UIActivityIndicatorView alloc] initWithActivityIndicatorStyle:UIActivityIndicatorViewStyleMedium];
            UIActivityIndicatorView *a2 = [[UIActivityIndicatorView alloc] initWithActivityIndicatorStyle:UIActivityIndicatorViewStyleLarge];
            [a1 startAnimating];
            [a2 startAnimating];
            UIButton *sys = [UIButton buttonWithType:UIButtonTypeSystem];
            [sys setTitle:@"System Button" forState:UIControlStateNormal];
            [st addArrangedSubview:HS(@[ Cap(@"Activity"), a1, a2, sys, [UIButton buttonWithType:UIButtonTypeContactAdd],
                                         [UIButton buttonWithType:UIButtonTypeDetailDisclosure], [UIButton buttonWithType:UIButtonTypeClose] ], 10)];
            UISegmentedControl *seg2 = [[UISegmentedControl alloc] initWithItems:@[ [UIImage systemImageNamed:@"list.bullet"],
                                                                                     [UIImage systemImageNamed:@"square.grid.2x2"] ]];
            seg2.selectedSegmentIndex = 0;
            [st addArrangedSubview:HS(@[ Cap(@"Image segments"), seg2 ], 10)];
        });
    } setup:nil];
    [r add:@"buttons" dwell:2.0 build:^UIViewController * {
        return Page(@"buttons", ^(CTSPageVC *vc, UIStackView *st) {
            NSArray *cfgs = @[ [UIButtonConfiguration plainButtonConfiguration], [UIButtonConfiguration grayButtonConfiguration],
                               [UIButtonConfiguration tintedButtonConfiguration], [UIButtonConfiguration filledButtonConfiguration],
                               [UIButtonConfiguration borderedProminentButtonConfiguration] ];
            NSString *names[] = {@"Plain", @"Gray", @"Tinted", @"Filled", @"Bordered Prominent"};
            for (int i = 0; i < 5; i++) {
                UIButtonConfiguration *c = cfgs[i];
                c.title = names[i];
                if (i == 3) { c.subtitle = @"With subtitle"; c.image = [UIImage systemImageNamed:@"paperplane.fill"]; c.imagePadding = 8; }
                if (i == 4) c.cornerStyle = UIButtonConfigurationCornerStyleCapsule;
                [st addArrangedSubview:[UIButton buttonWithConfiguration:c primaryAction:nil]];
            }
            UIButtonConfiguration *busy = [UIButtonConfiguration filledButtonConfiguration];
            busy.title = @"Loading";
            busy.showsActivityIndicator = YES;
            busy.baseBackgroundColor = [UIColor systemGreenColor];
            UIButtonConfiguration *large = [UIButtonConfiguration tintedButtonConfiguration];
            large.title = @"Large";
            large.buttonSize = UIButtonConfigurationSizeLarge;
            large.baseForegroundColor = [UIColor systemPinkColor];
            large.baseBackgroundColor = [UIColor systemPinkColor];
            [st addArrangedSubview:HS(@[ [UIButton buttonWithConfiguration:busy primaryAction:nil],
                                         [UIButton buttonWithConfiguration:large primaryAction:nil] ], 12)];
            UIButton *dis = [UIButton buttonWithConfiguration:[UIButtonConfiguration filledButtonConfiguration] primaryAction:nil];
            UIButtonConfiguration *dc = dis.configuration;
            dc.title = @"Disabled";
            dis.configuration = dc;
            dis.enabled = NO;
            [st addArrangedSubview:dis];
        });
    } setup:nil];

    /* ---- pickers ---- */
    void (^datePage)(NSString *, NSInteger, NSInteger) = ^(NSString *name, NSInteger style, NSInteger mode) {
        [r add:name dwell:2.2 build:^UIViewController * {
            return Page(name, ^(CTSPageVC *vc, UIStackView *st) {
                UIDatePicker *dp = [UIDatePicker new];
                dp.preferredDatePickerStyle = style;
                dp.datePickerMode = mode;
                dp.date = [NSDate dateWithTimeIntervalSince1970:1765280000]; /* 2025-12-09 */
                dp.tag = 9;
                [st addArrangedSubview:style == UIDatePickerStyleCompact ? HS(@[ Cap(@"Compact date"), dp ], 12) : dp];
            });
        } setup:style != UIDatePickerStyleCompact ? nil : ^(UIViewController *vc) {
            for (UIView *v in ((CTSPageVC *)vc).stack.subviews)
                for (UIView *w in v.subviews) if (w.tag == 9) [r tapView:w];
        }];
    };
    datePage(@"date-inline", UIDatePickerStyleInline, UIDatePickerModeDateAndTime);
    datePage(@"date-wheels", UIDatePickerStyleWheels, UIDatePickerModeDateAndTime);
    datePage(@"date-compact", UIDatePickerStyleCompact, UIDatePickerModeDate);
    [r add:@"picker" dwell:2.0 build:^UIViewController * {
        return Page(@"picker", ^(CTSPageVC *vc, UIStackView *st) {
            static CTSPickerDS *ds;
            ds = [CTSPickerDS new];
            UIPickerView *p = [UIPickerView new];
            p.dataSource = ds;
            p.delegate = ds;
            [p selectRow:2 inComponent:0 animated:NO];
            [p selectRow:30 inComponent:1 animated:NO];
            [st addArrangedSubview:p];
        });
    } setup:nil];

    /* ---- lists ---- */
    [r add:@"table-plain" dwell:2.4 build:^UIViewController * {
        CTSTable *t = [CTSTable new];
        t.style = UITableViewStylePlain;
        t.sections = Alpha();
        t.index = YES;
        t.swipe = YES;
        t.title = @"Contacts";
        return [[UINavigationController alloc] initWithRootViewController:t];
    } setup:^(UIViewController *nav) {
        CTSTable *t = ((UINavigationController *)nav).viewControllers.firstObject;
        CGRect row = [t.table rectForRowAtIndexPath:[NSIndexPath indexPathForRow:1 inSection:0]];
        CGFloat y = row.origin.y + row.size.height / 2;
        [r swipeFrom:CGPointMake(300, y) to:CGPointMake(120, y) inView:t.table ms:280];
    }];
    [r add:@"table-insetgrouped" dwell:2.0 build:^UIViewController * {
        CTSTable *t = [CTSTable new];
        t.style = UITableViewStyleInsetGrouped;
        t.sections = SettingsSections();
        t.settings = YES;
        t.title = @"Settings";
        return [[UINavigationController alloc] initWithRootViewController:t];
    } setup:nil];
    [r add:@"table-refresh" dwell:2.0 build:^UIViewController * {
        CTSTable *t = [CTSTable new];
        t.style = UITableViewStylePlain;
        t.sections = @[ @[ @"Feed", Rows(@"Post", 12) ] ];
        t.refresh = YES;
        t.title = @"Refresh";
        return [[UINavigationController alloc] initWithRootViewController:t];
    } setup:^(UIViewController *nav) {
        CTSTable *t = ((UINavigationController *)nav).viewControllers.firstObject;
        [(UIRefreshControl *)t.table.refreshControl beginRefreshing];
        [t.table setContentOffset:CGPointMake(0, t.table.contentOffset.y - 60) animated:YES];
    }];
    [r add:@"collection-list" dwell:2.0 build:^UIViewController * {
        CTSCollection *c = [CTSCollection new];
        c.title = @"Compositional List";
        UINavigationController *n = [[UINavigationController alloc] initWithRootViewController:c];
        n.navigationBar.prefersLargeTitles = YES;
        return n;
    } setup:nil];

    /* ---- text input ---- */
    [r add:@"textfield-keyboard" dwell:3.2 build:^UIViewController * {
        return Page(@"textfield-keyboard", ^(CTSPageVC *vc, UIStackView *st) {
            UITextField *tf = [UITextField new];
            tf.borderStyle = UITextBorderStyleRoundedRect;
            tf.placeholder = @"Rounded rect, autocorrect on";
            tf.autocorrectionType = UITextAutocorrectionTypeYes;
            tf.clearButtonMode = UITextFieldViewModeAlways;
            tf.tag = 9;
            pin(tf, 0, 36);
            [st addArrangedSubview:tf];
            UITextField *sec = [UITextField new];
            sec.borderStyle = UITextBorderStyleRoundedRect;
            sec.placeholder = @"Password";
            sec.secureTextEntry = YES;
            sec.text = @"secret";
            [st addArrangedSubview:sec];
            UITextField *icon = [UITextField new];
            icon.borderStyle = UITextBorderStyleNone;
            icon.backgroundColor = [UIColor secondarySystemFillColor];
            icon.layer.cornerRadius = 10;
            icon.leftView = [[UIImageView alloc] initWithImage:[UIImage systemImageNamed:@"magnifyingglass"]];
            icon.leftViewMode = UITextFieldViewModeAlways;
            icon.placeholder = @"Custom field with leftView";
            pin(icon, 0, 36);
            [st addArrangedSubview:icon];
            [st addArrangedSubview:L(@"Real tap on the first field, then text 'teh' committed: keyboard + predictive/autocorrect bar expected.", TS(UIFontTextStyleFootnote))];
        });
    } setup:^(UIViewController *vc) {
        for (UIView *v in ((CTSPageVC *)vc).stack.subviews) if (v.tag == 9) [r tapView:v];
        after(1.0, ^{ [r text:"teh"]; });
    }];
    [r add:@"keyboard-numpad" dwell:2.4 build:^UIViewController * {
        return Page(@"keyboard-numpad", ^(CTSPageVC *vc, UIStackView *st) {
            UITextField *tf = [UITextField new];
            tf.borderStyle = UITextBorderStyleRoundedRect;
            tf.placeholder = @"Number pad + accessory toolbar";
            tf.keyboardType = UIKeyboardTypeNumberPad;
            UIToolbar *bar = [[UIToolbar alloc] initWithFrame:CGRectMake(0, 0, 320, 44)];
            bar.items = @[ [[UIBarButtonItem alloc] initWithBarButtonSystemItem:UIBarButtonSystemItemFlexibleSpace target:nil action:nil],
                           [[UIBarButtonItem alloc] initWithBarButtonSystemItem:UIBarButtonSystemItemDone target:nil action:nil] ];
            tf.inputAccessoryView = bar;
            tf.tag = 9;
            [st addArrangedSubview:tf];
        });
    } setup:^(UIViewController *vc) {
        for (UIView *v in ((CTSPageVC *)vc).stack.subviews) if (v.tag == 9) [v becomeFirstResponder];
    }];
    [r add:@"keyboard-email-dark" dwell:2.4 build:^UIViewController * {
        CTSPageVC *p = Page(@"keyboard-email-dark", ^(CTSPageVC *vc, UIStackView *st) {
            UITextField *tf = [UITextField new];
            tf.borderStyle = UITextBorderStyleRoundedRect;
            tf.placeholder = @"email (dark mode)";
            tf.keyboardType = UIKeyboardTypeEmailAddress;
            tf.returnKeyType = UIReturnKeySend;
            tf.tag = 9;
            [st addArrangedSubview:tf];
        });
        p.overrideUserInterfaceStyle = UIUserInterfaceStyleDark;
        return p;
    } setup:^(UIViewController *vc) {
        for (UIView *v in ((CTSPageVC *)vc).stack.subviews) if (v.tag == 9) [v becomeFirstResponder];
    }];
    [r add:@"textview" dwell:2.4 build:^UIViewController * {
        return Page(@"textview", ^(CTSPageVC *vc, UIStackView *st) {
            UITextView *tv = [UITextView new];
            NSMutableAttributedString *s = [[NSMutableAttributedString alloc] initWithString:@"UITextView with "
                attributes:@{NSFontAttributeName : TS(UIFontTextStyleBody), NSForegroundColorAttributeName : [UIColor labelColor]}];
            [s appendAttributedString:[[NSAttributedString alloc] initWithString:@"bold" attributes:@{NSFontAttributeName : [UIFont boldSystemFontOfSize:17]}]];
            [s appendAttributedString:[[NSAttributedString alloc] initWithString:@", a link " attributes:@{NSFontAttributeName : TS(UIFontTextStyleBody)}]];
            [s appendAttributedString:[[NSAttributedString alloc] initWithString:@"example.com" attributes:@{NSLinkAttributeName : [NSURL URLWithString:@"https://example.com"], NSFontAttributeName : TS(UIFontTextStyleBody)}]];
            [s appendAttributedString:[[NSAttributedString alloc] initWithString:@" and a phone number 555-0100. Editable with the keyboard up; the caret should blink after this sentence." attributes:@{NSFontAttributeName : TS(UIFontTextStyleBody)}]];
            tv.attributedText = s;
            tv.backgroundColor = [UIColor secondarySystemBackgroundColor];
            tv.layer.cornerRadius = 12;
            tv.textContainerInset = UIEdgeInsetsMake(12, 8, 12, 8);
            tv.tag = 9;
            pin(tv, 0, 200);
            [st addArrangedSubview:tv];
        });
    } setup:^(UIViewController *vc) {
        for (UIView *v in ((CTSPageVC *)vc).stack.subviews) if (v.tag == 9) [v becomeFirstResponder];
    }];
    [r add:@"searchbar" dwell:2.0 build:^UIViewController * {
        return Page(@"searchbar", ^(CTSPageVC *vc, UIStackView *st) {
            UISearchBar *a = [UISearchBar new];
            a.placeholder = @"Default style";
            a.showsScopeBar = YES;
            a.scopeButtonTitles = @[ @"All", @"Mail", @"Files" ];
            UISearchBar *b = [UISearchBar new];
            b.searchBarStyle = UISearchBarStyleMinimal;
            b.text = @"Minimal with text";
            b.showsCancelButton = YES;
            UISearchBar *c = [UISearchBar new];
            c.searchBarStyle = UISearchBarStyleProminent;
            c.placeholder = @"Prominent";
            c.prompt = @"Prompt text";
            [st addArrangedSubview:a];
            [st addArrangedSubview:b];
            [st addArrangedSubview:c];
        });
    } setup:nil];

    /* ---- symbols + type ---- */
    [r add:@"sfsymbols" dwell:2.0 build:^UIViewController * {
        return Page(@"sfsymbols", ^(CTSPageVC *vc, UIStackView *st) {
            NSMutableArray *w = [NSMutableArray array];
            for (int i = UIImageSymbolWeightUltraLight; i <= UIImageSymbolWeightBlack; i++)
                [w addObject:[[UIImageView alloc] initWithImage:Sym(@"heart", 26, i)]];
            [st addArrangedSubview:Cap(@"Weights ultraLight…black (heart)")];
            [st addArrangedSubview:HS(w, 8)];
            NSMutableArray *sc = [NSMutableArray array];
            for (int i = UIImageSymbolScaleSmall; i <= UIImageSymbolScaleLarge; i++)
                [sc addObject:[[UIImageView alloc] initWithImage:[UIImage systemImageNamed:@"gearshape.fill"
                    withConfiguration:[UIImageSymbolConfiguration configurationWithPointSize:24 weight:UIImageSymbolWeightRegular scale:i]]]];
            [st addArrangedSubview:Cap(@"Scales small/medium/large")];
            [st addArrangedSubview:HS(sc, 12)];
            UIImageSymbolConfiguration *big = [UIImageSymbolConfiguration configurationWithPointSize:40 weight:UIImageSymbolWeightRegular];
            UIImageView *hier = [[UIImageView alloc] initWithImage:[UIImage systemImageNamed:@"cloud.sun.rain.fill"
                withConfiguration:[big configurationByApplyingConfiguration:[UIImageSymbolConfiguration configurationWithHierarchicalColor:[UIColor systemBlueColor]]]]];
            UIImageView *pal = [[UIImageView alloc] initWithImage:[UIImage systemImageNamed:@"person.crop.circle.badge.plus"
                withConfiguration:[big configurationByApplyingConfiguration:[UIImageSymbolConfiguration configurationWithPaletteColors:@[ [UIColor systemRedColor], [UIColor systemGreenColor] ]]]]];
            UIImageView *multi = [[UIImageView alloc] initWithImage:[UIImage systemImageNamed:@"cloud.sun.rain.fill"
                withConfiguration:[big configurationByApplyingConfiguration:[UIImageSymbolConfiguration configurationPreferringMulticolor]]]];
            UIImageView *tint = [[UIImageView alloc] initWithImage:[UIImage systemImageNamed:@"trash.fill" withConfiguration:big]];
            tint.tintColor = [UIColor systemPinkColor];
            [st addArrangedSubview:Cap(@"Hierarchical · Palette · Multicolor · Tinted")];
            [st addArrangedSubview:HS(@[ hier, pal, multi, tint ], 18)];
            NSMutableArray *var = [NSMutableArray array];
            for (int i = 0; i <= 3; i++)
                [var addObject:[[UIImageView alloc] initWithImage:[UIImage systemImageNamed:@"wifi" variableValue:i / 3.0 withConfiguration:big]]];
            [st addArrangedSubview:Cap(@"Variable value wifi 0, ⅓, ⅔, 1")];
            [st addArrangedSubview:HS(var, 18)];
            UIImage *missing = [UIImage systemImageNamed:@"definitely.not.a.symbol"];
            UIImage *heart = Sym(@"heart", 26, 4);
            LOG("info sfsymbols missingIsNil=%d heartSize=%.1fx%.1f heartScale=%.1f", missing == nil, heart.size.width, heart.size.height, heart.scale);
        });
    } setup:nil];
    [r add:@"fonts" dwell:2.0 build:^UIViewController * {
        return Page(@"fonts", ^(CTSPageVC *vc, UIStackView *st) {
            UIFontTextStyle styles[] = {UIFontTextStyleLargeTitle, UIFontTextStyleTitle1, UIFontTextStyleTitle2, UIFontTextStyleTitle3,
                                        UIFontTextStyleHeadline, UIFontTextStyleBody, UIFontTextStyleCallout, UIFontTextStyleSubheadline,
                                        UIFontTextStyleFootnote, UIFontTextStyleCaption1, UIFontTextStyleCaption2};
            const char *names[] = {"LargeTitle", "Title1", "Title2", "Title3", "Headline", "Body", "Callout", "Subheadline", "Footnote", "Caption1", "Caption2"};
            UIStackView *col = VS(@[], 0);
            for (int i = 0; i < 11; i++) {
                UIFont *f = TS(styles[i]);
                [col addArrangedSubview:L([NSString stringWithFormat:@"%s %.0fpt", names[i], f.pointSize], f)];
                LOG("info fonts style=%s size=%.1f name=%s lineHeight=%.2f", names[i], f.pointSize, S(f.fontName), f.lineHeight);
            }
            [st addArrangedSubview:col];
            CGFloat weights[] = {UIFontWeightUltraLight, UIFontWeightLight, UIFontWeightRegular, UIFontWeightSemibold, UIFontWeightBold, UIFontWeightBlack};
            NSMutableAttributedString *ws = [[NSMutableAttributedString alloc] initWithString:@""];
            for (int i = 0; i < 6; i++)
                [ws appendAttributedString:[[NSAttributedString alloc] initWithString:@"Aa " attributes:@{NSFontAttributeName : [UIFont systemFontOfSize:22 weight:weights[i]]}]];
            UILabel *wl = [UILabel new];
            wl.attributedText = ws;
            [st addArrangedSubview:wl];
            UIFont *base = [UIFont systemFontOfSize:20 weight:UIFontWeightSemibold];
            UIFont *rounded = [UIFont fontWithDescriptor:[base.fontDescriptor fontDescriptorWithDesign:UIFontDescriptorSystemDesignRounded] size:20];
            UIFont *serif = [UIFont fontWithDescriptor:[base.fontDescriptor fontDescriptorWithDesign:UIFontDescriptorSystemDesignSerif] size:20];
            UIFont *mono = [UIFont monospacedSystemFontOfSize:18 weight:UIFontWeightRegular];
            UIFont *italic = [UIFont italicSystemFontOfSize:18];
            [st addArrangedSubview:L(@"Rounded 0123456789", rounded)];
            [st addArrangedSubview:L(@"Serif (New York) Aa", serif)];
            [st addArrangedSubview:L(@"Monospaced 0O1lI", mono)];
            [st addArrangedSubview:L(@"Italic system font", italic)];
            LOG("info fonts rounded=%s serif=%s mono=%s italic=%s", S(rounded.fontName), S(serif.fontName), S(mono.fontName), S(italic.fontName));
            UITraitCollection *xxxl = [UITraitCollection traitCollectionWithPreferredContentSizeCategory:UIContentSizeCategoryExtraExtraExtraLarge];
            UITraitCollection *ax5 = [UITraitCollection traitCollectionWithPreferredContentSizeCategory:UIContentSizeCategoryAccessibilityExtraExtraExtraLarge];
            UIFont *b3 = [UIFont preferredFontForTextStyle:UIFontTextStyleBody compatibleWithTraitCollection:xxxl];
            UIFont *b5 = [UIFont preferredFontForTextStyle:UIFontTextStyleBody compatibleWithTraitCollection:ax5];
            [st addArrangedSubview:L([NSString stringWithFormat:@"Body XXXL %.0fpt", b3.pointSize], b3)];
            [st addArrangedSubview:L([NSString stringWithFormat:@"AX5 %.0f", b5.pointSize], b5)];
            LOG("info fonts bodyXXXL=%.1f bodyAX5=%.1f", b3.pointSize, b5.pointSize);
        });
    } setup:nil];
    [r add:@"labels" dwell:2.0 build:^UIViewController * {
        return Page(@"labels", ^(CTSPageVC *vc, UIStackView *st) {
            NSMutableAttributedString *s = [[NSMutableAttributedString alloc] initWithString:@""];
            UIFont *f = TS(UIFontTextStyleBody);
            [s appendAttributedString:[[NSAttributedString alloc] initWithString:@"Underline " attributes:@{NSFontAttributeName : f, NSUnderlineStyleAttributeName : @(UIUnderlineStyleSingle)}]];
            [s appendAttributedString:[[NSAttributedString alloc] initWithString:@"Strike " attributes:@{NSFontAttributeName : f, NSStrikethroughStyleAttributeName : @(UIUnderlineStyleSingle)}]];
            [s appendAttributedString:[[NSAttributedString alloc] initWithString:@"Kern " attributes:@{NSFontAttributeName : f, NSKernAttributeName : @(4)}]];
            [s appendAttributedString:[[NSAttributedString alloc] initWithString:@"Highlight" attributes:@{NSFontAttributeName : f, NSBackgroundColorAttributeName : [UIColor systemYellowColor]}]];
            [s appendAttributedString:[[NSAttributedString alloc] initWithString:@" inline symbol " attributes:@{NSFontAttributeName : f}]];
            [s appendAttributedString:[NSAttributedString attributedStringWithAttachment:[NSTextAttachment textAttachmentWithImage:[UIImage systemImageNamed:@"checkmark.seal.fill"]]]];
            UILabel *al = [UILabel new];
            al.attributedText = s;
            al.numberOfLines = 0;
            [st addArrangedSubview:al];
            UILabel *trunc = L(@"A single-line label that is far too long to fit and must be truncated with an ellipsis at the tail end", nil);
            trunc.numberOfLines = 1;
            [st addArrangedSubview:trunc];
            UILabel *mid = L(@"Middle truncation keeps the start and the end of this long line", nil);
            mid.numberOfLines = 1;
            mid.lineBreakMode = NSLineBreakByTruncatingMiddle;
            [st addArrangedSubview:mid];
            UILabel *fit = L(@"Shrinks to fit width automatically here", [UIFont systemFontOfSize:30]);
            fit.numberOfLines = 1;
            fit.adjustsFontSizeToFitWidth = YES;
            [st addArrangedSubview:fit];
            NSShadow *sh = [NSShadow new];
            sh.shadowOffset = CGSizeMake(2, 2);
            sh.shadowBlurRadius = 3;
            sh.shadowColor = [[UIColor blackColor] colorWithAlphaComponent:0.5];
            UILabel *shl = [UILabel new];
            shl.attributedText = [[NSAttributedString alloc] initWithString:@"Text shadow + outline"
                attributes:@{NSFontAttributeName : [UIFont boldSystemFontOfSize:28], NSShadowAttributeName : sh,
                             NSForegroundColorAttributeName : [UIColor systemOrangeColor], NSStrokeWidthAttributeName : @(-2),
                             NSStrokeColorAttributeName : [UIColor labelColor]}];
            [st addArrangedSubview:shl];
            UILabel *rtl = L(@"Right aligned · centered below", nil);
            rtl.textAlignment = NSTextAlignmentRight;
            [st addArrangedSubview:rtl];
            UILabel *ctr = L(@"Centered multi-line text that wraps onto a second line to check alignment", TS(UIFontTextStyleCallout));
            ctr.textAlignment = NSTextAlignmentCenter;
            [st addArrangedSubview:ctr];
        });
    } setup:nil];

    /* ---- appearance ---- */
    void (^colorsPage)(NSString *, BOOL) = ^(NSString *name, BOOL dark) {
        [r add:name dwell:2.0 build:^UIViewController * {
            CTSPageVC *p = Page(name, ^(CTSPageVC *vc, UIStackView *st) {
                NSArray *names = @[ @"systemBackground", @"secondarySystemBackground", @"tertiarySystemBackground", @"systemGroupedBackground",
                                    @"label", @"secondaryLabel", @"separator", @"systemFill", @"link", @"systemBlue", @"systemRed", @"systemGray6" ];
                NSArray *colors = @[ [UIColor systemBackgroundColor], [UIColor secondarySystemBackgroundColor], [UIColor tertiarySystemBackgroundColor],
                                     [UIColor systemGroupedBackgroundColor], [UIColor labelColor], [UIColor secondaryLabelColor], [UIColor separatorColor],
                                     [UIColor systemFillColor], [UIColor linkColor], [UIColor systemBlueColor], [UIColor systemRedColor], [UIColor systemGray6Color] ];
                UITraitCollection *tc = [UITraitCollection traitCollectionWithUserInterfaceStyle:dark ? UIUserInterfaceStyleDark : UIUserInterfaceStyleLight];
                for (NSUInteger i = 0; i < names.count; i++) {
                    char rgb[48];
                    rgbOf(colors[i], tc, rgb, sizeof rgb);
                    [st addArrangedSubview:Swatch([NSString stringWithFormat:@"%@ %s", names[i], rgb], colors[i])];
                    LOG("info %s color %s=%s", name.UTF8String, [names[i] UTF8String], rgb);
                }
                UISwitch *sw = [UISwitch new];
                sw.on = YES;
                UISegmentedControl *seg = [[UISegmentedControl alloc] initWithItems:@[ @"Light", @"Dark" ]];
                seg.selectedSegmentIndex = dark;
                [st addArrangedSubview:HS(@[ sw, seg ], 12)];
            });
            if (dark) p.overrideUserInterfaceStyle = UIUserInterfaceStyleDark;
            return p;
        } setup:^(UIViewController *vc) {
            LOG("info %s traitStyle=%ld", name.UTF8String, (long)vc.traitCollection.userInterfaceStyle);
        }];
    };
    colorsPage(@"colors-light", NO);
    colorsPage(@"colors-dark", YES);
    [r add:@"darkmode-table" dwell:2.0 build:^UIViewController * {
        CTSTable *t = [CTSTable new];
        t.style = UITableViewStyleInsetGrouped;
        t.sections = SettingsSections();
        t.settings = YES;
        t.title = @"Dark Settings";
        UINavigationController *n = [[UINavigationController alloc] initWithRootViewController:t];
        n.navigationBar.prefersLargeTitles = YES;
        n.overrideUserInterfaceStyle = UIUserInterfaceStyleDark;
        return n;
    } setup:nil];
    [r add:@"blur" dwell:2.0 build:^UIViewController * {
        CTSPageVC *p = Page(@"blur", nil);
        p.bare = YES;
        p.builder = ^(CTSPageVC *vc, UIStackView *unused) {
            UIImageView *bg = [[UIImageView alloc] initWithImage:Checker(800, 40)];
            bg.frame = CGRectMake(0, 0, 800, 1000);
            [vc.view addSubview:bg];
            NSInteger styles[] = {UIBlurEffectStyleSystemUltraThinMaterial, UIBlurEffectStyleSystemThinMaterial, UIBlurEffectStyleSystemMaterial,
                                  UIBlurEffectStyleSystemThickMaterial, UIBlurEffectStyleSystemChromeMaterial, UIBlurEffectStyleRegular,
                                  UIBlurEffectStyleProminent, UIBlurEffectStyleDark};
            const char *names[] = {"ultraThin", "thin", "material", "thick", "chrome", "regular", "prominent", "dark"};
            for (int i = 0; i < 8; i++) {
                UIBlurEffect *be = [UIBlurEffect effectWithStyle:styles[i]];
                UIVisualEffectView *ev = [[UIVisualEffectView alloc] initWithEffect:be];
                ev.frame = CGRectMake(16 + (i % 2) * 168, 70 + (i / 2) * 120, 160, 104);
                ev.layer.cornerRadius = 14;
                ev.clipsToBounds = YES;
                UIVisualEffectView *vib = [[UIVisualEffectView alloc] initWithEffect:[UIVibrancyEffect effectForBlurEffect:be style:UIVibrancyEffectStyleLabel]];
                vib.frame = ev.bounds;
                UILabel *l = L([NSString stringWithUTF8String:names[i]], TS(UIFontTextStyleHeadline));
                l.frame = CGRectMake(12, 12, 140, 24);
                [vib.contentView addSubview:l];
                UIImageView *img = [[UIImageView alloc] initWithImage:Sym(@"sparkles", 28, UIImageSymbolWeightRegular)];
                img.frame = CGRectMake(12, 50, 36, 36);
                [vib.contentView addSubview:img];
                [ev.contentView addSubview:vib];
                [vc.view addSubview:ev];
            }
        };
        return p;
    } setup:nil];
    [r add:@"shadows-corners" dwell:2.0 build:^UIViewController * {
        return Page(@"shadows-corners", ^(CTSPageVC *vc, UIStackView *st) {
            UIView *cv = Canvas(560);
            cv.backgroundColor = [UIColor secondarySystemBackgroundColor];
            [st addArrangedSubview:cv];
            struct { CGRect f; int kind; } items[] = {
                {{{16, 16}, {130, 90}}, 0}, {{{182, 16}, {130, 90}}, 1}, {{{16, 136}, {130, 90}}, 2}, {{{182, 136}, {130, 90}}, 3},
                {{{16, 256}, {130, 90}}, 4}, {{{182, 256}, {130, 90}}, 5}, {{{16, 376}, {130, 130}}, 6}, {{{182, 376}, {130, 130}}, 7}};
            const char *names[] = {"shadow", "shadowPath", "continuous r=24", "top corners", "border+radius", "masksToBounds", "circle mask", "maskView"};
            for (int i = 0; i < 8; i++) {
                UIView *v = [[UIView alloc] initWithFrame:items[i].f];
                v.backgroundColor = [UIColor systemBackgroundColor];
                CALayer *l = v.layer;
                switch (items[i].kind) {
                case 0: l.cornerRadius = 12; l.shadowOpacity = 0.35f; l.shadowRadius = 10; l.shadowOffset = CGSizeMake(0, 6); break;
                case 1: l.cornerRadius = 12; l.shadowOpacity = 0.5f; l.shadowRadius = 6; l.shadowOffset = CGSizeMake(4, 4);
                    l.shadowColor = [UIColor systemBlueColor].CGColor;
                    l.shadowPath = [UIBezierPath bezierPathWithRoundedRect:v.bounds cornerRadius:12].CGPath; break;
                case 2: l.cornerRadius = 24; l.cornerCurve = kCACornerCurveContinuous; v.backgroundColor = [UIColor systemTealColor]; break;
                case 3: l.cornerRadius = 20; l.maskedCorners = 1 | 2; v.backgroundColor = [UIColor systemPurpleColor]; break;
                case 4: l.cornerRadius = 16; l.borderWidth = 3; l.borderColor = [UIColor systemOrangeColor].CGColor; break;
                case 5: {
                    l.cornerRadius = 20; l.masksToBounds = YES; v.backgroundColor = [UIColor systemGreenColor];
                    UIView *inner = Box([UIColor systemRedColor], 0, 0);
                    inner.translatesAutoresizingMaskIntoConstraints = YES;
                    inner.frame = CGRectMake(-10, -10, 80, 60);
                    [v addSubview:inner];
                    break;
                }
                case 6: {
                    UIImageView *iv = [[UIImageView alloc] initWithImage:Checker(130, 13)];
                    iv.frame = v.bounds;
                    [v addSubview:iv];
                    CAShapeLayer *m = [CAShapeLayer layer];
                    m.path = [UIBezierPath bezierPathWithOvalInRect:v.bounds].CGPath;
                    l.mask = m;
                    break;
                }
                case 7: {
                    UIImageView *iv = [[UIImageView alloc] initWithImage:Checker(130, 13)];
                    iv.frame = v.bounds;
                    [v addSubview:iv];
                    UIImageView *mask = [[UIImageView alloc] initWithImage:Sym(@"star.fill", 100, UIImageSymbolWeightBlack)];
                    mask.frame = v.bounds;
                    mask.contentMode = UIViewContentModeScaleAspectFit;
                    v.maskView = mask;
                    break;
                }
                }
                [cv addSubview:v];
                UILabel *cap = Cap([NSString stringWithUTF8String:names[i]]);
                cap.frame = CGRectMake(items[i].f.origin.x, items[i].f.origin.y + items[i].f.size.height + 2, 150, 16);
                [cv addSubview:cap];
            }
        });
    } setup:nil];
    [r add:@"gradients" dwell:2.0 build:^UIViewController * {
        return Page(@"gradients", ^(CTSPageVC *vc, UIStackView *st) {
            UIView *cv = Canvas(560);
            [st addArrangedSubview:cv];
            NSArray *two = @[ (id)[UIColor systemBlueColor].CGColor, (id)[UIColor systemPinkColor].CGColor ];
            NSArray *four = @[ (id)[UIColor systemRedColor].CGColor, (id)[UIColor systemYellowColor].CGColor,
                               (id)[UIColor systemGreenColor].CGColor, (id)[UIColor systemBlueColor].CGColor ];
            for (int i = 0; i < 6; i++) {
                CAGradientLayer *g = [CAGradientLayer layer];
                g.frame = CGRectMake(16 + (i % 2) * 166, 8 + (i / 2) * 180, 150, 150);
                g.cornerRadius = 16;
                g.colors = i % 2 ? four : two;
                switch (i) {
                case 0: break; /* vertical default */
                case 1: g.startPoint = CGPointMake(0, 0.5); g.endPoint = CGPointMake(1, 0.5); g.locations = @[ @0, @0.2, @0.5, @1 ]; break;
                case 2: g.startPoint = CGPointMake(0, 0); g.endPoint = CGPointMake(1, 1); break;
                case 3: g.type = kCAGradientLayerRadial; g.startPoint = CGPointMake(0.5, 0.5); g.endPoint = CGPointMake(1, 1); break;
                case 4: g.type = kCAGradientLayerConic; g.startPoint = CGPointMake(0.5, 0.5); g.endPoint = CGPointMake(0.5, 0); break;
                case 5: g.colors = @[ (id)[UIColor clearColor].CGColor, (id)[UIColor blackColor].CGColor ]; break;
                }
                [cv.layer addSublayer:g];
            }
            const char *names[] = {"axial vertical", "4 stops + locations", "diagonal", "radial", "conic", "clear→black"};
            for (int i = 0; i < 6; i++) {
                UILabel *cap = Cap([NSString stringWithUTF8String:names[i]]);
                cap.frame = CGRectMake(16 + (i % 2) * 166, 160 + (i / 2) * 180, 150, 16);
                [cv addSubview:cap];
            }
        });
    } setup:nil];
    [r add:@"shapes" dwell:2.0 build:^UIViewController * {
        return Page(@"shapes", ^(CTSPageVC *vc, UIStackView *st) {
            UIView *cv = Canvas(560);
            [st addArrangedSubview:cv];
            CAShapeLayer *ring = [CAShapeLayer layer];
            ring.frame = CGRectMake(16, 8, 140, 140);
            ring.path = [UIBezierPath bezierPathWithOvalInRect:CGRectMake(10, 10, 120, 120)].CGPath;
            ring.fillColor = [UIColor clearColor].CGColor;
            ring.strokeColor = [UIColor systemGreenColor].CGColor;
            ring.lineWidth = 14;
            ring.lineCap = kCALineCapRound;
            ring.strokeEnd = 0.7;
            [cv.layer addSublayer:ring];
            CAShapeLayer *dash = [CAShapeLayer layer];
            dash.frame = CGRectMake(176, 8, 140, 140);
            dash.path = [UIBezierPath bezierPathWithRoundedRect:CGRectMake(6, 6, 128, 128) cornerRadius:20].CGPath;
            dash.fillColor = [[UIColor systemBlueColor] colorWithAlphaComponent:0.15].CGColor;
            dash.strokeColor = [UIColor systemBlueColor].CGColor;
            dash.lineWidth = 3;
            dash.lineDashPattern = @[ @10, @6 ];
            [cv.layer addSublayer:dash];
            CAShapeLayer *star = [CAShapeLayer layer];
            star.frame = CGRectMake(16, 170, 140, 140);
            UIBezierPath *sp = [UIBezierPath bezierPath];
            for (int k = 0; k < 5; k++) {
                double a = -1.5708 + k * 2 * 2.51327;
                CGPoint pt = CGPointMake(70 + 62 * cos(a), 70 + 62 * sin(a));
                if (k) [sp addLineToPoint:pt]; else [sp moveToPoint:pt];
            }
            [sp closePath];
            star.path = sp.CGPath;
            star.fillRule = kCAFillRuleEvenOdd;
            star.fillColor = [UIColor systemYellowColor].CGColor;
            star.strokeColor = [UIColor systemOrangeColor].CGColor;
            star.lineWidth = 2;
            star.lineJoin = kCALineJoinRound;
            [cv.layer addSublayer:star];
            CAShapeLayer *wave = [CAShapeLayer layer];
            wave.frame = CGRectMake(176, 170, 140, 140);
            UIBezierPath *wp = [UIBezierPath bezierPath];
            [wp moveToPoint:CGPointMake(0, 70)];
            for (int k = 0; k < 4; k++)
                [wp addQuadCurveToPoint:CGPointMake(35 * (k + 1), 70) controlPoint:CGPointMake(35 * k + 17.5, k % 2 ? 120 : 20)];
            wave.path = wp.CGPath;
            wave.fillColor = [UIColor clearColor].CGColor;
            wave.strokeColor = [UIColor systemPinkColor].CGColor;
            wave.lineWidth = 5;
            wave.lineCap = kCALineCapRound;
            [cv.layer addSublayer:wave];
            CAReplicatorLayer *rep = [CAReplicatorLayer layer];
            rep.frame = CGRectMake(16, 330, 140, 140);
            CALayer *bar = [CALayer layer];
            bar.frame = CGRectMake(66, 10, 8, 30);
            bar.cornerRadius = 4;
            bar.backgroundColor = [UIColor systemIndigoColor].CGColor;
            [rep addSublayer:bar];
            rep.instanceCount = 12;
            rep.instanceTransform = CATransform3DMakeRotation(6.28318 / 12, 0, 0, 1);
            rep.instanceAlphaOffset = -0.07f;
            [cv.layer addSublayer:rep];
            CALayer *persp = [CALayer layer];
            persp.frame = CGRectMake(196, 350, 100, 100);
            persp.backgroundColor = [UIColor systemTealColor].CGColor;
            persp.cornerRadius = 10;
            CATransform3D t = CATransform3DIdentity;
            t.m34 = -1.0 / 300;
            persp.transform = CATransform3DRotate(t, 0.8, 0, 1, 0);
            [cv.layer addSublayer:persp];
            const char *names[] = {"strokeEnd .7 round cap", "dashed rounded rect", "even-odd star", "quad curve", "replicator", "3D perspective"};
            for (int i = 0; i < 6; i++) {
                UILabel *cap = Cap([NSString stringWithUTF8String:names[i]]);
                cap.frame = CGRectMake(16 + (i % 2) * 160, 150 + (i / 2) * 162, 160, 16);
                [cv addSubview:cap];
            }
        });
    } setup:nil];
    [r add:@"emitter" dwell:2.4 build:^UIViewController * {
        return Page(@"emitter", ^(CTSPageVC *vc, UIStackView *st) {
            UIView *cv = Canvas(520);
            cv.backgroundColor = [UIColor blackColor];
            cv.layer.cornerRadius = 16;
            cv.clipsToBounds = YES;
            [st addArrangedSubview:cv];
            CAEmitterLayer *em = [CAEmitterLayer layer];
            em.frame = CGRectMake(0, 0, 328, 520);
            em.emitterPosition = CGPointMake(164, 480);
            em.emitterShape = kCAEmitterLayerLine;
            em.emitterSize = CGSizeMake(200, 1);
            em.renderMode = kCAEmitterLayerAdditive;
            NSMutableArray *cells = [NSMutableArray array];
            UIColor *cols[] = {[UIColor systemOrangeColor], [UIColor systemPinkColor], [UIColor systemTealColor]};
            for (int i = 0; i < 3; i++) {
                CAEmitterCell *c = [CAEmitterCell emitterCell];
                c.contents = (id)Dot(16, [UIColor whiteColor]).CGImage;
                c.birthRate = 30;
                c.lifetime = 4;
                c.velocity = 160;
                c.velocityRange = 60;
                c.emissionLongitude = -1.5708;
                c.emissionRange = 0.5f;
                c.scale = 0.6f;
                c.scaleRange = 0.3f;
                c.alphaSpeed = -0.25f;
                c.color = cols[i].CGColor;
                [cells addObject:c];
            }
            em.emitterCells = cells;
            [cv.layer addSublayer:em];
        });
    } setup:nil];
    [r add:@"scroll-zoom" dwell:2.2 build:^UIViewController * {
        CTSPageVC *p = Page(@"scroll-zoom", nil);
        p.bare = YES;
        p.builder = ^(CTSPageVC *vc, UIStackView *unused) {
            UIScrollView *sv = [[UIScrollView alloc] initWithFrame:vc.view.bounds];
            sv.autoresizingMask = 2 | 16;
            UIImageView *iv = [[UIImageView alloc] initWithImage:Checker(400, 25)];
            iv.frame = CGRectMake(0, 0, 400, 400);
            [sv addSubview:iv];
            sv.contentSize = CGSizeMake(400, 400);
            static CTSZoom *z;
            z = [CTSZoom new];
            z.target = iv;
            sv.delegate = z;
            sv.minimumZoomScale = 0.5;
            sv.maximumZoomScale = 4;
            sv.tag = 9;
            [vc.view addSubview:sv];
        };
        return p;
    } setup:^(UIViewController *vc) {
        for (UIView *v in vc.view.subviews)
            if (v.tag == 9) {
                UIScrollView *sv = (UIScrollView *)v;
                [sv setZoomScale:2.5 animated:YES];
                after(0.6, ^{
                    [sv setContentOffset:CGPointMake(200, 300) animated:NO];
                    [sv flashScrollIndicators];
                    LOG("info scroll-zoom zoom=%.2f contentSize=%.0fx%.0f offset=%.0f,%.0f", sv.zoomScale, sv.contentSize.width,
                        sv.contentSize.height, sv.contentOffset.x, sv.contentOffset.y);
                });
            }
    }];
    [r add:@"images" dwell:2.0 build:^UIViewController * {
        return Page(@"images", ^(CTSPageVC *vc, UIStackView *st) {
            UIImage *chk = Checker(200, 20);
            UIImageView *fit = [[UIImageView alloc] initWithImage:chk];
            fit.contentMode = UIViewContentModeScaleAspectFit;
            fit.backgroundColor = [UIColor systemGray5Color];
            pin(fit, 150, 90);
            UIImageView *fill = [[UIImageView alloc] initWithImage:chk];
            fill.contentMode = UIViewContentModeScaleAspectFill;
            fill.clipsToBounds = YES;
            pin(fill, 150, 90);
            [st addArrangedSubview:Cap(@"aspectFit · aspectFill clipped")];
            [st addArrangedSubview:HS(@[ fit, fill ], 12)];
            UIImageView *tmpl = [[UIImageView alloc] initWithImage:[Dot(40, [UIColor blackColor]) imageWithRenderingMode:UIImageRenderingModeAlwaysTemplate]];
            tmpl.tintColor = [UIColor systemGreenColor];
            UIImageView *orig = [[UIImageView alloc] initWithImage:Dot(40, [UIColor systemPurpleColor])];
            UIImageView *symTint = [[UIImageView alloc] initWithImage:Sym(@"bolt.fill", 34, UIImageSymbolWeightBold)];
            symTint.tintColor = [UIColor systemYellowColor];
            [st addArrangedSubview:Cap(@"template tinted green · original purple · tinted symbol")];
            [st addArrangedSubview:HS(@[ tmpl, orig, symTint ], 16)];
            UIImage *bubble = [Dot(40, [UIColor systemBlueColor]) resizableImageWithCapInsets:UIEdgeInsetsMake(19, 19, 19, 19)];
            UIImageView *stretch = [[UIImageView alloc] initWithImage:bubble];
            pin(stretch, 300, 50);
            [st addArrangedSubview:Cap(@"resizable cap insets (pill)")];
            [st addArrangedSubview:stretch];
            UIView *anim = Box([UIColor systemRedColor], 60, 60);
            anim.layer.cornerRadius = 12;
            anim.tag = 9;
            [st addArrangedSubview:Cap(@"repeating rotation animation")];
            [st addArrangedSubview:anim];
        });
    } setup:^(UIViewController *vc) {
        for (UIView *v in ((CTSPageVC *)vc).stack.subviews)
            if (v.tag == 9) {
                CABasicAnimation *a = [CABasicAnimation animationWithKeyPath:@"transform.rotation.z"];
                a.fromValue = @0;
                a.toValue = @(6.28318);
                a.duration = 2;
                a.repeatCount = 100;
                [v.layer addAnimation:a forKey:@"spin"];
            }
    }];
    [r add:@"hud-window" dwell:2.0 build:^{ return plainPage(@"hud-window"); } setup:^(UIViewController *vc) {
        UIWindow *w = [[UIWindow alloc] initWithWindowScene:r.window.windowScene];
        w.windowLevel = UIWindowLevelAlertValue + 1;
        w.backgroundColor = [[UIColor blackColor] colorWithAlphaComponent:0.2];
        UIViewController *hv = [UIViewController new];
        hv.view.backgroundColor = [UIColor clearColor];
        UIVisualEffectView *hud = [[UIVisualEffectView alloc] initWithEffect:[UIBlurEffect effectWithStyle:UIBlurEffectStyleSystemMaterial]];
        hud.frame = CGRectMake(0, 0, 150, 150);
        hud.center = CGPointMake(w.bounds.size.width / 2, w.bounds.size.height / 2);
        hud.layer.cornerRadius = 18;
        hud.clipsToBounds = YES;
        UIActivityIndicatorView *spin = [[UIActivityIndicatorView alloc] initWithActivityIndicatorStyle:UIActivityIndicatorViewStyleLarge];
        spin.center = CGPointMake(75, 62);
        [spin startAnimating];
        [hud.contentView addSubview:spin];
        UILabel *l = L(@"Loading…", TS(UIFontTextStyleHeadline));
        l.frame = CGRectMake(0, 100, 150, 24);
        l.textAlignment = NSTextAlignmentCenter;
        [hud.contentView addSubview:l];
        [hv.view addSubview:hud];
        w.rootViewController = hv;
        w.hidden = NO;
        r.overlay = w;
    }];
    [r add:@"statusbar-light" dwell:1.8 build:^UIViewController * {
        CTSPageVC *p = Page(@"statusbar-light", ^(CTSPageVC *vc, UIStackView *st) {
            vc.view.backgroundColor = RGB(20, 30, 80);
            UILabel *l = L(@"Dark navy background, preferredStatusBarStyle = lightContent: status bar text must be white.", nil);
            l.textColor = [UIColor whiteColor];
            [st addArrangedSubview:l];
        });
        p.statusStyle = UIStatusBarStyleLightContent;
        return p;
    } setup:^(UIViewController *vc) { [vc setNeedsStatusBarAppearanceUpdate]; }];
    [r add:@"haptics" dwell:1.8 build:^{ return plainPage(@"haptics"); } setup:^(UIViewController *vc) {
        UIImpactFeedbackGenerator *imp = [[UIImpactFeedbackGenerator alloc] initWithStyle:UIImpactFeedbackStyleMedium];
        [imp prepare];
        [imp impactOccurred];
        [[[UIImpactFeedbackGenerator alloc] initWithStyle:UIImpactFeedbackStyleHeavy] impactOccurredWithIntensity:0.8];
        UINotificationFeedbackGenerator *n = [UINotificationFeedbackGenerator new];
        [n notificationOccurred:UINotificationFeedbackTypeSuccess];
        UISelectionFeedbackGenerator *s = [UISelectionFeedbackGenerator new];
        [s selectionChanged];
        LOG("info haptics fired impact=2 notification=1 selection=1");
        after(0.8, ^{ LOG("haptics"); });
    }];
    [r add:@"share" dwell:2.8 build:^{ return plainPage(@"share"); } setup:^(UIViewController *vc) {
        UIActivityViewController *a = [[UIActivityViewController alloc] initWithActivityItems:@[ @"Hello from UIKitCTS", [NSURL URLWithString:@"https://example.com"] ]
                                                                        applicationActivities:nil];
        [vc presentViewController:a animated:YES completion:^{ LOG("event presented share"); }];
    }];

}

/* ------------------------------------------------------------------ */
static void uncaught(NSException *e) {
    LOG("exception uncaught name=%s reason=%s page=%lu", S(e.name), S(e.reason), (unsigned long)[CTSRunner shared].index);
}

static void start(UIWindow *w) {
    CTSRunner *r = [CTSRunner shared];
    r.window = w;
    r.pages = [NSMutableArray array];
    const char *only = getenv("UIKITCTS_ONLY");
    r.only = only ? [NSString stringWithUTF8String:only] : nil;
    const char *dw = getenv("UIKITCTS_DWELL");
    r.stretch = dw ? (double)[[NSString stringWithUTF8String:dw] doubleValue] : 1.0;
    if (r.stretch <= 0) r.stretch = 1.0;
    [[NSNotificationCenter defaultCenter] addObserverForName:UIKeyboardDidShowNotification object:nil queue:nil usingBlock:^(NSNotification *n) {
        r.keyboard = [n.userInfo[UIKeyboardFrameEndUserInfoKey] CGRectValue];
        LOG("event keyboard-shown frame=" RFMT, RECT(r.keyboard));
    }];
    {
        Class cls[] = {objc_getClass("UITableViewCell"), objc_getClass("UIAlertController"), objc_getClass("NSObject"),
                       objc_getClass("CTSPageVC"), objc_getClass("CTSMenuDelegate")};
        for (int i = 0; i < 5; i++) {
            NSString *s = NSStringFromClass(cls[i]);
            const char *cn = class_getName(cls[i]);
            NSString *c1 = [[NSString alloc] initWithCString:cn encoding:NSUTF8StringEncoding];
            char heap[128];
            snprintf(heap, sizeof heap, "%s", cn);
            NSString *c2 = [[NSString alloc] initWithCString:heap encoding:NSUTF8StringEncoding];
            NSString *c3 = [NSString stringWithUTF8String:cn];
            LOG("info foundation class=%s nsstring=%lu/'%s'/%s initWithCString(dsc)=%lu initWithCString(stack)=%lu stringWithUTF8String=%lu ptr=%p",
                cn, (unsigned long)s.length, S(s), CN(s), (unsigned long)c1.length, (unsigned long)c2.length, (unsigned long)c3.length, cn);
        }
    }
    addPages(r);
    LOG("start pages=%lu", (unsigned long)r.pages.count);
    w.rootViewController = [UIViewController new];
    [w makeKeyAndVisible];
    after(1.0, ^{ [r runFrom:0]; });
}

/* UIKITCTS_EARLY_SCREEN=1: read +[UIScreen mainScreen] from +load, before
 * UIApplicationMain, as SDKs in apps like Spotify do. The screen page then
 * shows whether that early screen kept the real scale. */
@interface CTSEarly : NSObject
@end
@implementation CTSEarly
+ (void)load {
    if (!getenv("UIKITCTS_EARLY_SCREEN")) return;
    UIScreen *s = [UIScreen mainScreen];
    LOG("info early mainScreen scale=%.2f bounds=" RFMT, s.scale, RECT(s.bounds));
}
@end

@interface CTSAppDelegate : UIResponder <UIApplicationDelegate>
@property(strong) UIWindow *window;
@end
@implementation CTSAppDelegate
- (BOOL)application:(UIApplication *)app didFinishLaunchingWithOptions:(NSDictionary *)opts {
    NSSetUncaughtExceptionHandler(uncaught);
    NSDictionary *info = [[NSBundle mainBundle] infoDictionary];
    LOG("launch scenes=%d", info[@"UIApplicationSceneManifest"] != nil);
    if (!info[@"UIApplicationSceneManifest"]) {
        /* Legacy app-delegate lifecycle, as in many older Objective-C apps. */
        self.window = [[UIWindow alloc] initWithFrame:[UIScreen mainScreen].bounds];
        start(self.window);
    }
    return YES;
}
@end

@interface CTSScene : UIResponder <UIWindowSceneDelegate>
@property(strong) UIWindow *window;
@end
@implementation CTSScene
- (void)scene:(UIScene *)scene willConnectToSession:(UISceneSession *)session options:(UISceneConnectionOptions *)options {
    self.window = [[UIWindow alloc] initWithWindowScene:(UIWindowScene *)scene];
    start(self.window);
}
@end

int main(int argc, char **argv) {
    @autoreleasepool {
        return UIApplicationMain(argc, argv, nil, @"CTSAppDelegate");
    }
}
