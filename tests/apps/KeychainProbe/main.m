/* Two launches in the same container. Seed must never quietly clean up an
 * unexpected item, and verify must never re-seed missing data. */
#include "../NetProbe/FixtureAPI.h"

@interface NSDictionary (KeychainProbe)
+ (instancetype)dictionaryWithObjects:(const id [])objects forKeys:(const id [])keys count:(unsigned long)count;
@end
extern NSString *const kSecClass, *const kSecClassGenericPassword, *const kSecAttrAccount,
                *const kSecAttrService, *const kSecValueData, *const kSecReturnData,
                *const kSecReturnAttributes, *const kSecMatchLimit, *const kSecMatchLimitOne;
extern int SecItemAdd(NSDictionary *, const void **);
extern int SecItemCopyMatching(NSDictionary *, const void **);
extern int SecItemUpdate(NSDictionary *, NSDictionary *);
extern int SecItemDelete(NSDictionary *);
extern const void *const kCFBooleanTrue;

static int status(const char *step, int actual, int expected) {
    if (actual == expected) return 1;
    printf("KeychainProbe: FAIL %s got %d expected %d\n", step, actual, expected);
    return 0;
}

static int check(NSDictionary *query, NSData *bytes) {
    const void *value = NULL;
    if (!status("copy", SecItemCopyMatching(query, &value), 0)) return 0;
    id result = (__bridge_transfer id)value;
    if ([result isKindOfClass:[NSDictionary class]] &&
        [[result objectForKey:kSecAttrAccount] isEqual:@"fixture"] &&
        [[result objectForKey:kSecAttrService] isEqual:@"ioswine.082"] &&
        [[result objectForKey:kSecValueData] isEqual:bytes]) return 1;
    printf("KeychainProbe: FAIL copy returned different type, attributes or bytes\n");
    return 0;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        const char *phase = argc > 1 ? argv[1] : getenv("IOSWINE_KEYCHAIN_PHASE");
        if (!phase) phase = "seed";
        id yes = (__bridge id)kCFBooleanTrue;
        NSDictionary *key = @{kSecClass:kSecClassGenericPassword, kSecAttrAccount:@"fixture", kSecAttrService:@"ioswine.082"};
        NSDictionary *read = @{kSecClass:kSecClassGenericPassword, kSecAttrAccount:@"fixture", kSecAttrService:@"ioswine.082",
                               kSecReturnData:yes, kSecReturnAttributes:yes, kSecMatchLimit:kSecMatchLimitOne};
        const uint8_t before[] = {0, 0x82, 0xff, 0}, after[] = {0xff, 0, 0x82, 1, 0};
        NSData *old = [NSData dataWithBytes:before length:sizeof(before)];
        NSData *updated = [NSData dataWithBytes:after length:sizeof(after)];
        if (!strcmp(phase, "seed")) {
            NSDictionary *add = @{kSecClass:kSecClassGenericPassword, kSecAttrService:@"ioswine.082", kSecAttrAccount:@"fixture", kSecValueData:old};
            if (!status("add", SecItemAdd(add, NULL), 0) || !status("duplicate", SecItemAdd(add, NULL), -25299) ||
                !check(read, old) || !status("update", SecItemUpdate(key, @{kSecValueData:updated}), 0) || !check(read, updated)) return 1;
        } else if (!strcmp(phase, "verify")) {
            if (!check(read, updated) || !status("delete", SecItemDelete(key), 0) ||
                !status("not found", SecItemCopyMatching(key, NULL), -25300) || !status("delete missing", SecItemDelete(key), -25300)) return 1;
        } else if (!strcmp(phase, "isolated")) {
            if (!status("other container", SecItemCopyMatching(key, NULL), -25300)) return 1;
        } else { printf("KeychainProbe: expected seed, verify, or isolated\n"); return 2; }
        printf("KeychainProbe: PASS %s\n", phase);
        return 0;
    }
}
