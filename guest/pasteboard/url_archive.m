#import "url_archive.h"
#include "pasteboard_bridge.h"

enum { UTF8 = 4, BinaryPlist = 200 };

NSData *pastedURLArchive(NSData *utf8) {
    if (!iwpb_is_http_url(utf8.bytes, utf8.length)) return nil;
    NSString *string = [[NSString alloc] initWithData:utf8 encoding:UTF8];
    if (!string || ![NSURL URLWithString:string].host.length) return nil;
    /* PBCoercionRegistry's NSURL exporter writes [absoluteString, @""]
     * when the URL has no base. No URL/file access is involved. */
    return [NSPropertyListSerialization dataWithPropertyList:@[string, @""] format:BinaryPlist options:0 error:0];
}

NSData *pastedHTTPTextFromArchive(NSData *archive) {
    if (archive.length < 8 || archive.length > IWPB_MAX_TEXT_BYTES ||
        __builtin_memcmp(archive.bytes, "bplist00", 8)) return nil;
    NSArray *pair;
    @try { pair = [NSPropertyListSerialization propertyListWithData:archive options:0 format:0 error:0]; }
    @catch (id e) { (void)e; return nil; }
    if (![pair isKindOfClass:[NSArray class]] || pair.count != 2) return nil;
    NSString *value = [pair objectAtIndexedSubscript:0], *base = [pair objectAtIndexedSubscript:1];
    if (![value isKindOfClass:[NSString class]] || ![base isKindOfClass:[NSString class]]) return nil;
    if (!base.length) {
        NSData *bytes = [value dataUsingEncoding:UTF8];
        return iwpb_is_http_url(bytes.bytes, bytes.length) && [NSURL URLWithString:value].host.length ? bytes : nil;
    }
    NSData *baseBytes = [base dataUsingEncoding:UTF8];
    if (!iwpb_is_http_url(baseBytes.bytes, baseBytes.length)) return nil;
    NSURL *baseURL = [NSURL URLWithString:base];
    if (!baseURL.host.length) return nil;
    NSURL *url = [NSURL URLWithString:value relativeToURL:baseURL];
    if (!url.host.length) return nil;
    NSData *text = [url.absoluteString dataUsingEncoding:UTF8];
    return iwpb_is_http_url(text.bytes, text.length) ? text : nil;
}
