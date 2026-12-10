#import "service.h"
#import "provider.h"
#include "bridge_adapter.h"

/* One peer, two names. Foundation serializes incoming calls on this connection.
 * The probe thread reads only the atomic receipts. */
@interface FixtureBoard : NSObject
@property(nonatomic,strong) PBItemCollection *collection;
@property(nonatomic,strong) NSXPCConnection *provider;
@property(nonatomic,strong) NSData *hostData;
@end
@implementation FixtureBoard
- (void)dealloc { [_provider invalidate]; }
@end

typedef void (^LookupReply)(PBItemCollection *, NSError *);
typedef void (^SaveReply)(PBSaveResponse *, NSError *);
typedef void (^ItemReply)(NSData *, PBSecurityScopedURLWrapper *, PBResponseMetadata *, NSError *);

static NSString *fixtureName;
static NSXPCListener *listener;
static NSXPCConnection *peer;
static unsigned helloSeen, helloReturned, saves[BoardCount], deletions;
static pasted_bridge_t hostBridge;
static uint8_t bridgeScratch[IWPB_MAX_TEXT_BYTES];

static void zeroScratch(size_t len) {
    volatile uint8_t *p = bridgeScratch;
    size_t i;
    if (len > sizeof(bridgeScratch)) len = sizeof(bridgeScratch);
    for (i = 0; i < len; i++) p[i] = 0u;
}

static NSString *pickSyncType(NSArray *types) {
    if ([types containsObject:@"public.utf8-plain-text"]) return @"public.utf8-plain-text";
    if ([types containsObject:@"public.plain-text"]) return @"public.plain-text";
    if ([types containsObject:@"public.url"]) return @"public.url";
    return nil;
}

unsigned contentSaves(enum BoardKind kind) { return __atomic_load_n(&saves[kind], __ATOMIC_ACQUIRE); }
unsigned namedDeletions(void) { return __atomic_load_n(&deletions, __ATOMIC_ACQUIRE); }

static enum BoardKind kindOfName(NSString *name) {
    if ([fixtureName isEqualToString:name]) return Named;
    if ([PBGeneralPasteboardName isEqualToString:name]) return General;
    return BoardCount;
}

@interface FixturePasted : NSObject {
    FixtureBoard *boards[BoardCount];
    unsigned long long state;
}
@end

@implementation FixturePasted
- (BOOL)listener:(NSXPCListener *)sender shouldAcceptNewConnection:(NSXPCConnection *)connection {
    if (sender != listener || !connection || peer || connection.processIdentifier != getpid()) {
        LOG("peer rejected"); return NO;
    }
    NSXPCInterface *interface = PBNewClientToServerXPCInterface();
    if (!interface) return NO;
    peer = connection;
    [connection setExportedInterface:interface];
    [connection setExportedObject:self];
    [connection resume];
    LOG("same-process peer accepted");
    return YES;
}
- (void)helloCompletionBlock:(void (^)(void))reply {
    __atomic_store_n(&helloSeen, 1, __ATOMIC_RELEASE);
    reply();
}
- (void)syncGeneralFromBridge {
    if (!pasted_bridge_is_enabled(&hostBridge)) return;
    int64_t currentCount = boards[General] ? (int64_t)boards[General].collection.changeCount : 0;
    size_t len = 0u;
    int64_t nextCount = currentCount;
    int isUrl = 0;
    uint16_t flags = 0u;
    uint16_t status = IWPB_STATUS_UNAVAILABLE;
    pasted_bridge_action_t act = pasted_bridge_pull_general(
        &hostBridge, currentCount, bridgeScratch, sizeof(bridgeScratch),
        &len, &nextCount, &isUrl, &flags, &status);
    if (act == PASTED_BRIDGE_UPDATED_TEXT && len > 0u) {
        NSData *data = [NSData dataWithBytes:bridgeScratch length:len];
        zeroScratch(len);
        PBItem *item = data ? [PBItem itemWithData:data type:@"public.utf8-plain-text"] : nil;
        if (item && isUrl) {
            [item addDataRepresentationType:@"public.url"
                                     loader:^id(void (^completion)(NSData *, NSError *)) {
                completion(data, nil);
                return nil;
            }];
        }
        if (item) {
            id objs[1] = { item };
            NSArray *items = [NSArray arrayWithObjects:objs count:1];
            PBItemCollection *col = [[PBItemCollection alloc] initWithItems:items];
            if (col) {
                col.name = PBGeneralPasteboardName;
                col.persistent = YES;
                col.changeCount = (long)nextCount;
                if (!col.UUID) col.UUID = [NSUUID UUID];
                FixtureBoard *board = [FixtureBoard new];
                board.collection = col;
                board.hostData = data;
                boards[General] = board;
                ++state;
                LOG("bridge pull status=%u len=%lu count=%ld url=%d flags=0x%x",
                    status, (unsigned long)len, (long)nextCount, isUrl, flags);
            }
        }
    } else if (act == PASTED_BRIDGE_UPDATED_EMPTY) {
        PBItemCollection *col = [PBItemCollection new];
        if (col) {
            col.name = PBGeneralPasteboardName;
            col.persistent = YES;
            col.changeCount = (long)nextCount;
            if (!col.UUID) col.UUID = [NSUUID UUID];
            FixtureBoard *board = [FixtureBoard new];
            board.collection = col;
            boards[General] = board;
            ++state;
            LOG("bridge pull empty status=%u count=%ld flags=0x%x",
                status, (long)nextCount, flags);
        }
    }
}
- (void)pasteboardWithName:(NSString *)name createIfNeeded:(BOOL)create completionBlock:(LookupReply)reply {
    enum BoardKind k = kindOfName(name);
    if (k == BoardCount) { reply(nil, PBNotAuthorizedError(nil)); return; }
    if (k == General) [self syncGeneralFromBridge];
    if (!boards[k] && (create || k == General)) {
        FixtureBoard *board = [FixtureBoard new];
        board.collection = [PBItemCollection new];
        board.collection.name = name;
        board.collection.persistent = YES;
        if (board.collection) boards[k] = board;
    }
    PBItemCollection *collection = boards[k].collection;
    LOG("lookup board=%d create=%d found=%d", k, create, collection != nil);
    reply(collection, collection ? nil : PBPasteboardNameNotAvailableError(name, nil));
}
- (void)localGeneralPasteboardCompletionBlock:(LookupReply)reply {
    LOG("localGeneral");
    [self pasteboardWithName:PBGeneralPasteboardName createIfNeeded:YES completionBlock:reply];
}
- (void)savePasteboard:(PBItemCollection *)collection dataProviderEndpoint:(NSXPCListenerEndpoint *)endpoint
       completionBlock:(SaveReply)reply {
    enum BoardKind k = kindOfName(collection.name);
    NSUInteger items = collection.items.count;
    LOG("save board=%d items=%lu endpoint=%d", k, items, endpoint != nil);
    if (k == BoardCount || !collection.UUID || !collection.persistent || items > 1) {
        reply(nil, PBNotAuthorizedError(nil)); return;
    }
    FixtureBoard *next = [FixtureBoard new];
    if (items) {
        next.provider = connectProvider(endpoint);
        if (!next.provider) { reply(nil, PBPasteboardNameNotAvailableError(collection.name, nil)); return; }
    }
    long currentCount = boards[k].collection.changeCount;
    long count = currentCount + 1;
    if (k == General && pasted_bridge_is_enabled(&hostBridge)) {
        int64_t nextCount = count;
        int unchanged = 0;
        uint16_t status = IWPB_STATUS_UNAVAILABLE;
        int pushRc = IWPB_ERR_NOHELPER;
        size_t pushLen = 0u;
        if (items == 0) {
            pushRc = pasted_bridge_push_general(&hostBridge, NULL, 0u, (int64_t)currentCount,
                                                &nextCount, &unchanged, &status);
        } else {
            PBItem *item = collection.items[0];
            NSString *syncType = pickSyncType(item.availableTypes);
            if (syncType) {
                NSError *fetchErr = nil;
                NSData *bytes = fetchProviderBytes(next.provider, 0, syncType, &fetchErr);
                if (bytes && !fetchErr) {
                    pushLen = bytes.length;
                    pushRc = pasted_bridge_push_general(
                        &hostBridge, (const uint8_t *)bytes.bytes, bytes.length,
                        (int64_t)currentCount, &nextCount, &unchanged, &status);
                }
            }
        }
        if (pushRc == IWPB_OK && status == IWPB_STATUS_OK) {
            count = (long)nextCount;
        }
        LOG("bridge push rc=%d status=%u len=%lu count=%ld unchanged=%d",
            pushRc, status, (unsigned long)pushLen, count, unchanged);
    }
    PBSaveResponse *response = [[PBSaveResponse alloc] initWithNotificationState:state + 1
                                                                     changeCount:count sharingToken:nil];
    if (!next || !response) { reply(nil, PBPasteboardNameNotAvailableError(collection.name, nil)); return; }
    collection.changeCount = count;
    next.collection = collection;
    boards[k] = next;
    ++state;
    if (items) __atomic_fetch_add(&saves[k], 1, __ATOMIC_RELEASE);
    LOG("saved board=%d count=%ld", k, count);
    reply(response, nil);
}
- (void)requestItemFromPasteboardWithName:(NSString *)name UUID:(NSUUID *)uuid
                    authenticationMessage:(BKSHIDEventAuthenticationMessage *)auth itemIndex:(NSUInteger)index
                           typeIdentifier:(NSString *)type dataOwner:(long)owner loadContext:(PBLoadRequestContext *)context
                          completionBlock:(ItemReply)reply {
    (void)auth; (void)owner; (void)context;
    enum BoardKind k = kindOfName(name);
    FixtureBoard *board = k == BoardCount ? nil : boards[k];
    if ((!board.provider && !board.hostData) ||
        ![board.collection.UUID isEqual:uuid] ||
        index >= board.collection.items.count) {
        reply(nil, nil, nil, PBNotAuthorizedError(nil)); return;
    }
    PBItem *item = board.collection.items[index];
    if (![item.availableTypes containsObject:type]) { reply(nil, nil, nil, PBNotAuthorizedError(nil)); return; }
    if (board.hostData) {
        BOOL ok = board.hostData.length <= IWPB_MAX_TEXT_BYTES;
        LOG("load board=%d hostBytesAccepted=%d", k, ok);
        reply(ok ? board.hostData : nil, nil, nil, ok ? nil : PBNotAuthorizedError(nil));
        return;
    }
    LOG("load board=%d", k);
    NSError *failure = nil;
    NSData *bytes = fetchProviderBytes(board.provider, index, type, &failure);
    if (!bytes && !failure) failure = PBNotAuthorizedError(nil);
    LOG("provider bytesAccepted=%d error=%ld", bytes != nil && !failure, failure.code);
    reply(failure ? nil : bytes, nil, nil, failure);
}
- (void)deletePersistentPasteboardWithName:(NSString *)name completionBlock:(void (^)(unsigned long long, NSError *))reply {
    if (kindOfName(name) != Named || !boards[Named]) { reply(0, PBNotAuthorizedError(nil)); return; }
    boards[Named] = nil;
    __atomic_fetch_add(&deletions, 1, __ATOMIC_RELEASE);
    LOG("deleted named");
    reply(++state, nil);
}
- (void)didPasteContentsFromPasteboardWithName:(NSString *)name UUID:(NSUUID *)uuid completionBlock:(void (^)(void))reply {
    (void)name; (void)uuid; reply();
}
- (void)requestSecurePasteAuthenticationMessageWithContext:(NSUInteger)context forClientVersionedPID:(long)pid
                                           completionBlock:(void (^)(BKSHIDEventAuthenticationMessage *, NSError *))reply {
    (void)context; (void)pid; LOG("authentication declined"); reply(nil, PBNotAuthorizedError(nil));
}
- (void)getAllPasteboardsCompletionBlock:(void (^)(NSArray *, NSError *))reply {
    reply(nil, PBNotAuthorizedError(nil));
}
- (void)getRemoteContentForLayerContextWithId:(NSUInteger)identifier slotStyle:(UISSlotStyle *)style
                               pasteButtonTag:(PBPasteButtonTag *)tag completionBlock:(void (^)(UISSlotRemoteContent *, NSError *))reply {
    (void)identifier; (void)style; (void)tag; reply(nil, PBNotAuthorizedError(nil));
}
- (void)requestPatternDetectionsFromPasteboardWithName:(NSString *)name UUID:(NSUUID *)uuid
                                 authenticationMessage:(BKSHIDEventAuthenticationMessage *)auth itemIndex:(NSUInteger)index
                                              patterns:(NSSet *)patterns needValues:(BOOL)values dataOwner:(long)owner
                                       completionBlock:(void (^)(NSDictionary *, NSError *))reply {
    (void)name; (void)uuid; (void)auth; (void)index; (void)patterns; (void)values; (void)owner;
    reply(nil, PBNotAuthorizedError(nil));
}
- (void)performJanitorialTasksCompletionBlock:(void (^)(void))reply { reply(); }  /* No on-disk state. */
@end

BOOL startFixtureService(NSString *name) {
    int kr = pastedLookup();
    if (kr != 1102 || !name.length) { LOG("requires absent service status=%d", kr); return NO; }
    if (pasted_bridge_init_from_env(&hostBridge, getenv(IWPB_ENV_ENABLE),
                                    getenv(IWPB_ENV_SOCKET), IWPB_DEFAULT_TIMEOUT_MS)) {
        LOG("clipboard bridge opt-in enabled");
    }
    fixtureName = name;
    static FixturePasted *service;
    service = [FixturePasted new];
    listener = [[NSXPCListener alloc] initWithMachServiceName:@"com.apple.pasteboard.pasted"];
    [listener setDelegate:service];
    [listener resume];
    /* libxpc may finish its check-in after resume returns. Do not poison the
     * framework's cached connection with an initial unknown-service error. */
    NSDate *end = [NSDate dateWithTimeIntervalSinceNow:5];
    while ((kr = pastedLookup()) == 1102 && end.timeIntervalSinceNow > 0) {
        [[NSRunLoop currentRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.02]];
    }
    if (kr) { LOG("listener lookup failed status=%d", kr); return NO; }
    LOG("listener published; framework hello");
    [[PBServerConnection defaultConnection] helloCompletionBlock:^{ __atomic_store_n(&helloReturned, 1, __ATOMIC_RELEASE); }];
    end = [NSDate dateWithTimeIntervalSinceNow:5];
    while (!__atomic_load_n(&helloReturned, __ATOMIC_ACQUIRE) && end.timeIntervalSinceNow > 0) {
        [[NSRunLoop currentRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.02]];
    }
    return __atomic_load_n(&helloSeen, __ATOMIC_ACQUIRE) && __atomic_load_n(&helloReturned, __ATOMIC_ACQUIRE);
}
