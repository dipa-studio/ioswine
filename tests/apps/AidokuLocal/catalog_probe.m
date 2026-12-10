/* Read-only Foundation CLI for Aidoku 0.9's Local Files directory predicates.
 * Use a private fixture home (like the app), or pass an existing absolute
 * Documents/Local path while keeping the probe's own HOME separate. */
#import "../NetProbe/FixtureAPI.h"

@interface NSFileManager : NSObject
+ (instancetype)defaultManager;
- (NSArray *)URLsForDirectory:(unsigned long)directory inDomains:(unsigned long)domains;
- (NSArray *)contentsOfDirectoryAtURL:(NSURL *)url includingPropertiesForKeys:(NSArray *)keys
                              options:(unsigned long)options error:(NSError **)error;
@end
@interface NSURL (CatalogProbe)
+ (instancetype)fileURLWithPath:(NSString *)path isDirectory:(_Bool)isDirectory;
- (NSURL *)URLByAppendingPathComponent:(NSString *)component isDirectory:(_Bool)isDirectory;
- (_Bool)getResourceValue:(id *)value forKey:(NSString *)key error:(NSError **)error;
- (NSString *)absoluteString;
- (NSString *)lastPathComponent;
- (NSString *)pathExtension;
@end
@interface NSString (CatalogProbe)
- (NSString *)lowercaseString;
@end
@interface NSNumber : NSObject
- (_Bool)boolValue;
@end

extern NSString *const NSURLIsDirectoryKey;
enum { NSDocumentDirectory = 9, NSUserDomainMask = 1, NSDirectoryEnumerationSkipsHiddenFiles = 1 << 2 };

#define LOG(fmt, ...) do { printf("CatalogProbe: " fmt "\n", ##__VA_ARGS__); fflush(NULL); } while (0)

static const char *text(NSString *string) {
    const char *utf8 = [string UTF8String];
    return utf8 ? utf8 : "(nil)";
}

static void report_error(NSError *error) {
    if (!error) {
        LOG("NSError=nil");
        return;
    }
    LOG("NSError domain=%s code=%ld detail=%s", text([error domain]), [error code], text([error description]));
}

static NSArray *contents(NSURL *directory) {
    LOG("list url=%s keys=nil skipsHiddenFiles=YES", text([directory absoluteString]));
    NSError *error = nil;
    NSArray *entries = [[NSFileManager defaultManager] contentsOfDirectoryAtURL:directory includingPropertiesForKeys:nil
                                                                        options:NSDirectoryEnumerationSkipsHiddenFiles error:&error];
    if (entries) LOG("list count=%lu", [entries count]);
    else LOG("list result=nil (no count)");
    if (!entries || error) report_error(error);
    return entries;
}

static int scan(NSURL *root) {
    NSArray *entries = contents(root);
    if (!entries) return 2;
    unsigned long folders = 0, archives = 0, expected = 0;
    _Bool metadataError = 0;
    for (unsigned long i = 0; i < [entries count]; ++i) {
        NSURL *child = [entries objectAtIndex:i];
        LOG("child name=%s url=%s", text([child lastPathComponent]), text([child absoluteString]));
        id value = nil;
        NSError *error = nil;
        _Bool ok = [child getResourceValue:&value forKey:NSURLIsDirectoryKey error:&error];
        LOG("getResourceValue ok=%d NSURLIsDirectoryKey=%s", ok, text([value description]));
        if (!ok || error || ![value isKindOfClass:[NSNumber class]]) {
            report_error(error);
            metadataError = 1;
            continue;
        }
        if (![value boolValue]) continue;
        ++folders;
        if (![[child lastPathComponent] isEqual:@"SignalBook"]) continue;

        /* Keep the URL returned by the enumeration, as the scanner does. */
        NSArray *files = contents(child);
        if (!files) return 2;
        for (unsigned long j = 0; j < [files count]; ++j) {
            NSURL *file = [files objectAtIndex:j];
            NSString *ext = [[file pathExtension] lowercaseString];
            _Bool archive = [ext isEqual:@"cbz"] || [ext isEqual:@"zip"];
            LOG("entry archive=%d name=%s url=%s", archive, text([file lastPathComponent]), text([file absoluteString]));
            if (archive) {
                ++archives;
                if ([[file lastPathComponent] isEqual:@"Chapter-01.cbz"]) ++expected;
            }
        }
    }
    LOG("Local folders=%lu SignalBook archives=%lu Chapter-01.cbz matches=%lu", folders, archives, expected);
    if (metadataError) return 2;
    return expected == 1 ? 0 : 1;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        NSURL *root = nil;
        if (argc == 1) {
            LOG("URLsForDirectory Documents/userDomain");
            NSArray *documents = [[NSFileManager defaultManager] URLsForDirectory:NSDocumentDirectory inDomains:NSUserDomainMask];
            LOG("Documents URLs=%lu", [documents count]);
            if (![documents count]) return 2;
            root = [[documents objectAtIndex:0] URLByAppendingPathComponent:@"Local" isDirectory:1];
        } else if (argc == 2 && argv[1][0] == '/') {
            NSString *path = [NSString stringWithUTF8String:argv[1]];
            if (path) root = [NSURL fileURLWithPath:path isDirectory:1];
        } else {
            LOG("usage: CatalogProbe [/absolute/path/to/Documents/Local]");
            return 2;
        }
        if (!root) { LOG("invalid Local URL"); return 2; }
        return scan(root);
    }
}
