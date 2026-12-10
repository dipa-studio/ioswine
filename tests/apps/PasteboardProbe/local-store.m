/* Exercise UIKit's own process-local collection map on 23G90. */
#import "PasteboardAPI.h"

@interface UIPasteboard (LocalStoreProbe)
@property(nonatomic, getter=isPersistent) BOOL persistent;
@end

extern struct __sFILE *__stderrp;
struct __sFILE *freopen(const char *, const char *, struct __sFILE *);

#define LOG(fmt, ...) do { printf("PasteboardLocal: " fmt "\n", ##__VA_ARGS__); fflush(0); } while (0)

/* Only caller-created, identity-checked boards may enter the data test. */
static UIPasteboard *openBoard(NSString *name, BOOL create) __attribute__((ns_returns_retained)) {
    if (create && [UIPasteboard pasteboardWithName:name create:NO]) return nil;
    UIPasteboard *board = [UIPasteboard pasteboardWithName:name create:create];
    return [name isEqualToString:board.name] ? board : nil;
}

static BOOL removeBoard(NSString *name) {
    [UIPasteboard removePasteboardWithName:name];
    return [UIPasteboard pasteboardWithName:name create:NO] == nil;
}

static BOOL writeAndCheck(UIPasteboard *board, NSString *name, NSString *value) {
    long before = board.changeCount;
    board.string = value;
    NSDate *deadline = [NSDate dateWithTimeIntervalSinceNow:2];
    NSRunLoop *loop = [NSRunLoop currentRunLoop];
    BOOL matched = NO, advanced = NO;
    do {
        /* Resolve by name each time; returning the same ObjC handle is fine. */
        UIPasteboard *reopened = openBoard(name, NO);
        matched = reopened && [value isEqualToString:reopened.string];
        advanced = reopened && before >= 0 && reopened.changeCount > before;
        if (matched && advanced) break;
        [loop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.05]];
    } while (deadline.timeIntervalSinceNow > 0);
    LOG("reopenedMatch=%d countAdvanced=%d", matched, advanced);
    return matched && advanced;
}

static int exercise(UIPasteboard *a, UIPasteboard *b, NSString *nameA, NSString *nameB) {
    LOG("initialPersistentA=%d initialPersistentB=%d", a.persistent, b.persistent);
    a.persistent = NO;
    b.persistent = NO;
    BOOL local = !a.persistent && !b.persistent;
    LOG("requestedNonpersistent=1 bothReportNonpersistent=%d", local);
    if (!local) return 2;

    NSString *nonce = [NSUUID UUID].UUIDString;
    if (!nonce.length) return 3;
    NSString *first = [@"árvíz\n🍐: " stringByAppendingString:nonce];
    NSString *second = [@"Második\n🍓: " stringByAppendingString:nonce];
    NSString *other = [@"Másik tábla\n🍋: " stringByAppendingString:nonce];
    if (!first || !second || !other) return 3;

    long bBefore = b.changeCount;
    LOG("write=A1");
    if (!writeAndCheck(a, nameA, first)) return 1;
    BOOL otherEmpty = b.string == nil && b.changeCount == bBefore;
    LOG("unwrittenBUnchanged=%d", otherEmpty);
    if (!otherEmpty) return 1;

    long aFirstCount = a.changeCount;
    LOG("write=B1");
    if (!writeAndCheck(b, nameB, other)) return 1;
    BOOL aUnchanged = [first isEqualToString:a.string] && a.changeCount == aFirstCount;
    LOG("firstAUnchanged=%d", aUnchanged);
    if (!aUnchanged) return 1;

    long bWrittenCount = b.changeCount;
    LOG("write=A2");
    if (!writeAndCheck(a, nameA, second)) return 1;
    UIPasteboard *reopenedB = openBoard(nameB, NO);
    BOOL bUnchanged = [other isEqualToString:reopenedB.string] && reopenedB.changeCount == bWrittenCount;
    LOG("writtenBUnchanged=%d", bUnchanged);
    return bUnchanged ? 0 : 1;
}

static int probe(void) {
    /* Do not publish fixture data if a real or emulated pasted is present. */
    mach_port_t port = 0;
    int kr = bootstrap_look_up(bootstrap_port, "com.apple.pasteboard.pasted", &port);
    if (port) mach_port_deallocate(mach_task_self_, port);
    if (kr != 1102 || port) { LOG("requiresAbsentService=1 status=%d", kr); return 2; }

    NSString *nonce = [NSUUID UUID].UUIDString;
    if (!nonce.length) return 3;
    NSString *nameA = [@"org.ioswine.fixture.local-a." stringByAppendingString:nonce];
    NSString *nameB = [@"org.ioswine.fixture.local-b." stringByAppendingString:nonce];
    if (!nameA || !nameB) return 3;

    UIPasteboard *a = nil, *b = nil;
    int status = 2;
    @try {
        a = openBoard(nameA, YES);
        if (a) b = openBoard(nameB, YES);
        LOG("createdA=%d createdB=%d", a != nil, b != nil);
        if (a && b) status = exercise(a, b, nameA, nameB);
    } @finally {
        @try {
            if (a) {
                NSString *savedB = status == 0 ? b.string : nil;
                long countB = status == 0 ? b.changeCount : -1;
                BOOL removed = removeBoard(nameA);
                LOG("removedA=%d", removed);
                if (!removed) status = 1;
                if (status == 0) {
                    UIPasteboard *remaining = openBoard(nameB, NO);
                    BOOL intact = [savedB isEqualToString:remaining.string] && remaining.changeCount == countB;
                    LOG("deletingAPreservedB=%d", intact);
                    if (!intact) status = 1;
                }
            }
        } @finally {
            if (b) {
                BOOL removed = removeBoard(nameB);
                LOG("removedB=%d", removed);
                if (!removed) status = 1;
            }
        }
    }
    return status;
}

int main(void) {
    /* UIKit itself logs the board name when its initial persistence save fails. */
    if (!freopen("/dev/null", "w", __stderrp)) { LOG("stderr setup failed"); return 3; }
    @autoreleasepool {
        int status;
        @try { status = probe(); }
        @catch (id exception) { (void)exception; LOG("exception"); status = 3; }
        LOG("result=%d", status);
        return status;
    }
}
