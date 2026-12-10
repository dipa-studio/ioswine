/* Ordinary UIKit client. Run only with the private, nonce-scoped PC peer. */
#import "../PasteboardAPI.h"

@interface NSString (PCFixture)
+ (instancetype)stringWithUTF8String:(const char *)bytes;
@end
@interface NSURL : NSObject
+ (instancetype)URLWithString:(NSString *)str;
@property(readonly) NSString *absoluteString;
@end
@interface UIPasteboard (PCFixture)
+ (instancetype)generalPasteboard;
@property(nonatomic,copy) NSURL *URL;
@end

static BOOL probe(const char *mode) {
    const char *nonce = getenv("IOSWINE_TEST_CLIP_NONCE"), *socket = getenv("IOSWINE_CLIPBOARD_SOCKET");
    const char *secret = getenv("IOSWINE_TEST_CLIP_CANARY");
    if (!mode || !nonce || !socket || !secret || !strcmp(nonce, secret)) return NO;
    NSString *tag = [NSString stringWithUTF8String:nonce];
    NSString *canary = [NSString stringWithUTF8String:secret];
    if (canary.length != 32 || tag.length != 32 || ![[@"@ioswine-pb-pc." stringByAppendingString:tag]
                             isEqualToString:[NSString stringWithUTF8String:socket]]) return NO;
    mach_port_t port = 0;
    int kr = bootstrap_look_up(bootstrap_port, "com.apple.pasteboard.pasted", &port);
    BOOL found = kr == 0 && port != 0;
    if (port && mach_port_deallocate(mach_task_self_, port)) return NO;
    if (!strcmp(mode, "off")) return !found && kr == 1102;
    if (!found) return NO;
    if (!strcmp(mode, "named")) {
        NSString *name = [@"org.ioswine.private." stringByAppendingString:tag];
        UIPasteboard *named = [UIPasteboard pasteboardWithName:name create:YES];
        if (named && ![name isEqualToString:named.name]) return NO;
        named.string = [@"Private fixture " stringByAppendingString:canary];
        [UIPasteboard removePasteboardWithName:name];
    } else {
        UIPasteboard *general = [UIPasteboard generalPasteboard];
        if (!general) return !strcmp(mode, "denied");
        if (!strcmp(mode, "text")) {
            NSString *expected = [@"PC → vendég 🌱\n" stringByAppendingString:canary];
            if (![expected isEqualToString:general.string]) return NO;
            general.string = [@"Vendég → PC 🍐\n" stringByAppendingString:canary];
        } else if (!strcmp(mode, "url")) {
            NSString *expected = [@"https://incoming.invalid/" stringByAppendingString:canary];
            if (![expected isEqualToString:general.URL.absoluteString]) return NO;
            general.URL = [NSURL URLWithString:[@"https://outgoing.invalid/" stringByAppendingString:canary]];
        } else if (!strcmp(mode, "file")) {
            general.URL = [NSURL URLWithString:[@"file:///no-such-ioswine-test-file/" stringByAppendingString:canary]];
        } else if (!strcmp(mode, "denied")) {
            if (general.string || general.URL) return NO;
        } else return NO;
    }
    /* UIKit may issue the save asynchronously. Only the external peer can
     * confirm the actual bytes and the number of SET_TEXT calls. */
    [[NSRunLoop currentRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.4]];
    return YES;
}

int main(void) {
    @autoreleasepool {
        BOOL passed = NO;
        @try { passed = probe(getenv("IOSWINE_TEST_CLIP_MODE")); }
        @catch (id e) { (void)e; }
        printf("ClipboardRuntimeProbe: result=%d\n", !passed);
        fflush(0);
        return !passed;
    }
}
