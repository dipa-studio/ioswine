#import "service.h"

@interface NSString (FixtureUnits)
- (unsigned short)characterAtIndex:(NSUInteger)index;
@end

static BOOL exactString(NSString *expected, NSString *actual) {
    if (!actual || expected.length != actual.length) return NO;
    for (NSUInteger i = 0; i < expected.length; ++i) {
        if ([expected characterAtIndex:i] != [actual characterAtIndex:i]) return NO;
    }
    return YES;
}

static UIPasteboard *reopen(enum BoardKind kind, NSString *name) {
    return kind == General ? [UIPasteboard generalPasteboard] : [UIPasteboard pasteboardWithName:name create:NO];
}

static BOOL writeAndRead(enum BoardKind kind, UIPasteboard *board, NSString *name, NSString *value) {
    if (![name isEqualToString:board.name] || !value.length) return NO;
    long before = board.changeCount;
    unsigned previousSaves = contentSaves(kind);
    LOG("public write board=%d before=%ld", kind, before);
    board.string = value;
    NSDate *end = [NSDate dateWithTimeIntervalSinceNow:4];
    BOOL matches, advanced, saved;
    do {
        UIPasteboard *again = reopen(kind, name);
        if (![name isEqualToString:again.name]) return NO;
        saved = contentSaves(kind) > previousSaves;
        matches = saved && exactString(value, again.string);
        advanced = before >= 0 && again.changeCount > before;
        if (matches && advanced) break;
        [[NSRunLoop currentRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.05]];
    } while (end.timeIntervalSinceNow > 0);
    LOG("public read board=%d saved=%d exact=%d countAdvanced=%d", kind, saved, matches, advanced);
    return matches && advanced;
}

static int probe(void) {
    NSString *nonce = [NSUUID UUID].UUIDString;
    if (!nonce.length) return 3;
    NSString *name = [@"org.ioswine.fixture.pasted." stringByAppendingString:nonce];
    if (!startFixtureService(name)) { LOG("framework hello failed"); return 2; }
    LOG("framework hello returned from fixture");
    if ([UIPasteboard pasteboardWithName:name create:NO]) return 2;
    UIPasteboard *named = [UIPasteboard pasteboardWithName:name create:YES];
    BOOL owned = [name isEqualToString:named.name];
    BOOL namedOK = NO, generalOK = NO, removed = NO;
    NSString *a = [@"Név: a\u0301rvíz 🍐\n" stringByAppendingString:nonce];
    NSString *b = [@"Általános 🧑‍🔬\nMásodik sor: " stringByAppendingString:nonce];
    @try {
        if (owned) namedOK = writeAndRead(Named, named, name, a);
        generalOK = writeAndRead(General, [UIPasteboard generalPasteboard], PBGeneralPasteboardName, b);
        if (namedOK) namedOK = exactString(a, reopen(Named, name).string);
    } @finally {
        if (owned) {
            unsigned before = namedDeletions();
            [UIPasteboard removePasteboardWithName:name];
            removed = !reopen(Named, name) && namedDeletions() > before;
        }
    }
    if (generalOK) generalOK = exactString(b, [UIPasteboard generalPasteboard].string);
    LOG("named=%d general=%d namedDeleted=%d", namedOK, generalOK, removed);

    /* Ordinary generalPasteboard lookup can use the named selector. Exercise
     * the separate temporary-local-general RPC without changing UIKit state. */
    NSError *error = nil;
    PBItemCollection *local = [[PBServerConnection defaultConnection]
        localGeneralPasteboardWithAuthenticationBlock:nil dataOwnerBlock:nil error:&error];
    BOOL localOK = !error && [PBGeneralPasteboardName isEqualToString:local.name] && local.items.count == 1 &&
                   local.changeCount > 0;
    LOG("localGeneralMetadata=%d error=%ld", localOK, error.code);
    return namedOK && generalOK && removed && localOK ? 0 : 1;
}

int main(void) {
    @autoreleasepool {
        int status = 2;
        const char *mode = getenv("IOSWINE_PASTED_PROBE");
        if (mode && !strcmp(mode, "1")) {
            @try { status = probe(); }
            @catch (id exception) { (void)exception; LOG("exception"); status = 3; }
        } else LOG("requires IOSWINE_PASTED_PROBE=1");
        LOG("result=%d", status);
        return status;
    }
}
