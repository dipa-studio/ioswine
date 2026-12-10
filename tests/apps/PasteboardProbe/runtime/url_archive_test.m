/* Host Foundation implementation, same conversion functions as the guest.
 * Check the archive itself as well as an independently constructed provider
 * result. All data is synthetic; report no string or error object. */
#import "url_archive.h"
#include <assert.h>
#include <stdio.h>

static NSData *utf8(NSString *s) { return [s dataUsingEncoding:4]; }
static NSData *plist(id obj) {
    return [NSPropertyListSerialization dataWithPropertyList:obj format:200 options:0 error:0];
}

int main(void) {
    @autoreleasepool {
        NSString *absolute = @"https://incoming.invalid/a%20b?q=c%2Fd#r";
        NSData *archive = pastedURLArchive(utf8(absolute));
        NSUInteger format = 0;
        NSArray *pair = [NSPropertyListSerialization propertyListWithData:archive options:0 format:&format error:0];
        assert(format == 200 && pair.count == 2);
        assert([absolute isEqualToString:[pair objectAtIndexedSubscript:0]]);
        assert([@"" isEqualToString:[pair objectAtIndexedSubscript:1]]);
        NSString *outgoing = @"http://outgoing.invalid:8080/a%20b?x=1#test";
        assert([utf8(outgoing) isEqual:pastedHTTPTextFromArchive(plist(@[outgoing, @""]))]);
        assert([utf8(@"https://base.invalid/root/item") isEqual:
            pastedHTTPTextFromArchive(plist(@[@"item", @"https://base.invalid/root/"]))]);
        assert(!pastedURLArchive(utf8(@"file:///private/no-such-file")));
        assert(!pastedHTTPTextFromArchive(utf8(absolute)));
        assert(!pastedHTTPTextFromArchive(utf8(@"bplist00not-an-archive")));
        assert(!pastedHTTPTextFromArchive(plist(@[absolute])));
        assert(!pastedHTTPTextFromArchive(plist(@[absolute, @"", @"extra"])));
        assert(!pastedHTTPTextFromArchive(plist(@[utf8(absolute), @""])));
        assert(!pastedHTTPTextFromArchive(plist(@[absolute, utf8(@"")])));
        assert(!pastedHTTPTextFromArchive(plist(@[@"file:///private/no-such-file", @""])));
        assert(!pastedHTTPTextFromArchive(plist(@[@"file:///private/no-such-file", absolute])));
        assert(!pastedHTTPTextFromArchive(plist(@[@"test", @"file:///private/"])));
        assert(!pastedHTTPTextFromArchive(plist(@[@"relative-only", @""])));
        assert(!pastedHTTPTextFromArchive(plist(@[@"custom:private", @""])));
        assert(!pastedHTTPTextFromArchive(plist(@[@"https://bad.invalid/a b", @""])));
        puts("URL archive: incoming binary pair, independent outgoing URL, relative HTTP base and rejection controls passed");
    }
    return 0;
}
