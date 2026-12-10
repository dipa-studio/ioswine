#import "PastedAPI.h"

@interface UIPasteboard : NSObject
+ (instancetype)generalPasteboard;
+ (instancetype)pasteboardWithName:(NSString *)name create:(BOOL)create;
+ (void)removePasteboardWithName:(NSString *)name;
@property(readonly) NSString *name;
@property(readonly) long changeCount;
@property(nonatomic,copy) NSString *string;
@end
int printf(const char *, ...) __attribute__((format(printf, 1, 2)));
struct __sFILE;
int fflush(struct __sFILE *);
#define LOG(fmt, ...) do { printf("PasteboardPasted: " fmt "\n", ##__VA_ARGS__); fflush(0); } while (0)

/* Per-process receipts from the named peer, independent of UIKit's caches. */
enum BoardKind { Named, General, BoardCount };
BOOL startFixtureService(NSString *named);
unsigned contentSaves(enum BoardKind kind);
unsigned namedDeletions(void);
