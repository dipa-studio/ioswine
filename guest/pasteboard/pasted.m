#import "provider.h"
#import "url_archive.h"
#include "bridge_adapter.h"

typedef void (^LookupReply)(PBItemCollection *, NSError *);
typedef void (^SaveReply)(PBSaveResponse *, NSError *);
typedef void (^ItemReply)(NSData *, PBSecurityScopedURLWrapper *, PBResponseMetadata *, NSError *);

static NSXPCListener *listener;
static pasted_bridge_t configuration; /* No connection is opened at startup. */

static BOOL general(NSString *name) { return [PBGeneralPasteboardName isEqualToString:name]; }

/* A file or rich item with a text fallback is not a plain-text copy. Only
 * request bytes of a public data representation; never dereference a URL. */
static NSString *publicType(PBItem *item) {
    NSArray *types = item.availableTypes;
    if (!types.count || types.count > 6) return nil;
    for (NSUInteger i = 0; i < types.count; i++) {
        NSString *type = types[i];
        /* 23G90 PBItem data loader registers preferredRepresentation=0;
         * file-copy and open-in-place registrations are never requested. */
        if ([item visibilityForType:type] != 0 || [item preferredRepresentationForType:type] != 0) return nil;
        if (![@"public.utf8-plain-text" isEqualToString:type] && ![@"public.plain-text" isEqualToString:type] &&
            ![@"public.url" isEqualToString:type] && ![@"public.text" isEqualToString:type] &&
            ![@"public.utf16-plain-text" isEqualToString:type] && ![@"public.utf16-external-plain-text" isEqualToString:type]) return nil;
    }
    if ([types containsObject:@"public.url"]) return @"public.url";
    if ([types containsObject:@"public.utf8-plain-text"]) return @"public.utf8-plain-text";
    return [types containsObject:@"public.plain-text"] ? @"public.plain-text" : nil;
}

/* Only metadata crosses in a lookup. On decode Apple's PBServerConnection
 * installs its server-backed item loaders. No peer can get cached content. */
static PBItemCollection *metadata(BOOL text, BOOL url, NSUUID *uuid, long count) {
    PBItemCollection *col;
    if (text) {
        PBItem *item = [PBItem new];
        id (^loader)(void (^)(NSData *, NSError *)) = ^id(void (^done)(NSData *, NSError *)) {
            done(nil, PBNotAuthorizedError(nil)); return nil;
        };
        [item addDataRepresentationType:@"public.utf8-plain-text" loader:loader];
        if (url) [item addDataRepresentationType:@"public.url" loader:loader];
        col = [[PBItemCollection alloc] initWithItems:@[item]];
    } else col = [PBItemCollection new];
    col.name = PBGeneralPasteboardName;
    col.persistent = YES;
    col.UUID = uuid ? uuid : [NSUUID UUID];
    col.changeCount = count;
    return col;
}

/* NSXPC serializes incoming requests on each connection. Each peer owns its
 * own socket, revision/UUID and scratch; writes go to the common host board. */
@interface IOSWinePastedSession : NSObject {
    pasted_bridge_t bridge;
    PBItemCollection *board;
    uint64_t revision, generation;
    long count;
    uint8_t scratch[IWPB_MAX_TEXT_BYTES];
}
@property(nonatomic,strong) NSXPCConnection *peer;
@end

@implementation IOSWinePastedSession
- (void)configure { bridge = configuration; }
- (void)dealloc { if (bridge.enabled) pasted_bridge_close(&bridge); }
- (void)helloCompletionBlock:(void (^)(void))reply { reply(); }
- (void)pasteboardWithName:(NSString *)name createIfNeeded:(BOOL)create completionBlock:(LookupReply)reply {
    (void)create;
    if (!general(name)) { reply(nil, PBNotAuthorizedError(nil)); return; }
    uint64_t version;
    uint16_t flags, status;
    if (iwpb_client_get_meta(&bridge.client, &version, &flags, &status) != IWPB_OK ||
        (status != IWPB_STATUS_OK && status != IWPB_STATUS_EMPTY) ||
        (flags & (IWPB_FLAG_SENSITIVE | IWPB_FLAG_CACHED))) {
        board = nil;
        reply(nil, PBNotAuthorizedError(nil)); return;
    }
    if (!board || version != revision || generation != bridge.client.connection_generation) {
        board = metadata(status == IWPB_STATUS_OK && !(flags & IWPB_FLAG_NON_TEXT),
                         (flags & IWPB_FLAG_IS_URL) != 0, nil, ++count);
        revision = version;
        generation = bridge.client.connection_generation;
    }
    reply(board, board ? nil : PBNotAuthorizedError(nil));
}
- (void)localGeneralPasteboardCompletionBlock:(LookupReply)reply {
    [self pasteboardWithName:PBGeneralPasteboardName createIfNeeded:NO completionBlock:reply];
}
- (void)savePasteboard:(PBItemCollection *)collection dataProviderEndpoint:(NSXPCListenerEndpoint *)endpoint
       completionBlock:(SaveReply)reply {
    if (!general(collection.name) || !collection.UUID || !collection.persistent || collection.items.count != 1 ||
        collection.localOnly || collection.expirationDate || collection.originatorDataOwner != 0 ||
        [collection isDeviceLockedPasteboard] || [collection isOrWasRemote]) {
        reply(nil, PBNotAuthorizedError(nil)); return;
    }
    NSString *type = publicType(collection.items[0]);
    NSXPCConnection *provider = type ? connectProvider(endpoint) : nil;
    NSData *data = provider ? fetchProviderBytes(provider, 0, type, 0) : nil;
    [provider invalidate];
    if ([@"public.url" isEqualToString:type]) data = pastedHTTPTextFromArchive(data);
    BOOL url = iwpb_is_http_url(data.bytes, data.length);
    if (!data.length) {
        reply(nil, PBNotAuthorizedError(nil)); return;
    }
    int64_t next;
    /* A pooled stream may have timed out while the user was editing. Start
     * the mutation on a fresh authenticated peer: no ambiguous SET replay. */
    iwpb_client_close(&bridge.client);
    if (pasted_bridge_push_general(&bridge, data.bytes, data.length, count, &next, NULL, NULL) != IWPB_OK) {
        board = nil; /* No private echo on offline/denied/ambiguous writes. */
        reply(nil, PBNotAuthorizedError(nil)); return;
    }
    count = (long)next;
    revision = bridge.last_bridge_count;
    generation = bridge.client.connection_generation;
    board = metadata(YES, url, collection.UUID, count);
    PBSaveResponse *response = [[PBSaveResponse alloc] initWithNotificationState:(unsigned long long)count
                                                                    changeCount:count sharingToken:nil];
    reply(response, response ? nil : PBNotAuthorizedError(nil));
}
- (void)requestItemFromPasteboardWithName:(NSString *)name UUID:(NSUUID *)uuid
                    authenticationMessage:(BKSHIDEventAuthenticationMessage *)auth itemIndex:(NSUInteger)index
                           typeIdentifier:(NSString *)type dataOwner:(long)owner loadContext:(PBLoadRequestContext *)context
                          completionBlock:(ItemReply)reply {
    if (!general(name) || auth || owner != 0 || context.pasteSharingToken || index != 0 ||
        ![board.UUID isEqual:uuid] || board.items.count != 1 ||
        ![[(PBItem *)board.items[0] availableTypes] containsObject:type]) {
        reply(nil, nil, nil, PBNotAuthorizedError(nil)); return;
    }
    size_t len;
    uint64_t version;
    uint16_t flags, status;
    int rc = iwpb_client_get_text(&bridge.client, scratch, sizeof scratch, &len, &version, &flags, &status);
    BOOL allowed = rc == IWPB_OK && status == IWPB_STATUS_OK &&
        !(flags & (IWPB_FLAG_NON_TEXT | IWPB_FLAG_SENSITIVE | IWPB_FLAG_CACHED)) &&
        version == revision && generation == bridge.client.connection_generation;
    NSData *data = allowed ? [NSData dataWithBytes:scratch length:len] : nil;
    if ([@"public.url" isEqualToString:type]) data = pastedURLArchive(data);
    /* A truncated socket frame can leave a partial value even when len=0. */
    volatile uint8_t *p = scratch;
    for (size_t i = 0; i < (rc == IWPB_OK ? len : sizeof scratch); ++i) p[i] = 0;
    if (!data) board = nil;
    reply(data, nil, nil, data ? nil : PBNotAuthorizedError(nil));
}
- (void)deletePersistentPasteboardWithName:(NSString *)name completionBlock:(void (^)(unsigned long long, NSError *))reply {
    (void)name; reply(0, PBNotAuthorizedError(nil));
}
- (void)requestSecurePasteAuthenticationMessageWithContext:(NSUInteger)context forClientVersionedPID:(long)pid
                                           completionBlock:(void (^)(BKSHIDEventAuthenticationMessage *, NSError *))reply {
    (void)context; (void)pid; reply(nil, PBNotAuthorizedError(nil));
}
- (void)requestPatternDetectionsFromPasteboardWithName:(NSString *)name UUID:(NSUUID *)uuid
                                 authenticationMessage:(BKSHIDEventAuthenticationMessage *)auth itemIndex:(NSUInteger)index
                                              patterns:(NSSet *)patterns needValues:(BOOL)values dataOwner:(long)owner
                                       completionBlock:(void (^)(NSDictionary *, NSError *))reply {
    (void)name; (void)uuid; (void)auth; (void)index; (void)patterns; (void)values; (void)owner;
    reply(nil, PBNotAuthorizedError(nil));
}
- (void)getAllPasteboardsCompletionBlock:(void (^)(NSArray *, NSError *))reply { reply(nil, PBNotAuthorizedError(nil)); }
- (void)getRemoteContentForLayerContextWithId:(NSUInteger)identifier slotStyle:(UISSlotStyle *)style
                               pasteButtonTag:(PBPasteButtonTag *)tag completionBlock:(void (^)(UISSlotRemoteContent *, NSError *))reply {
    (void)identifier; (void)style; (void)tag; reply(nil, PBNotAuthorizedError(nil));
}
- (void)didPasteContentsFromPasteboardWithName:(NSString *)name UUID:(NSUUID *)uuid completionBlock:(void (^)(void))reply {
    (void)name; (void)uuid; reply();
}
- (void)performJanitorialTasksCompletionBlock:(void (^)(void))reply { reply(); }
@end

@interface IOSWinePastedListener : NSObject @end
@implementation IOSWinePastedListener
- (BOOL)listener:(NSXPCListener *)sender shouldAcceptNewConnection:(NSXPCConnection *)connection {
    if (sender != listener || connection.processIdentifier != getpid()) return NO;
    NSXPCInterface *interface = PBNewClientToServerXPCInterface();
    IOSWinePastedSession *session = [IOSWinePastedSession new];
    if (!session || !interface) return NO;
    [session configure];
    session.peer = connection;
    [connection setInvalidationHandler:^{ session.peer = nil; }];
    [connection setExportedInterface:interface];
    [connection setExportedObject:session];
    [connection resume];
    return YES;
}
@end

/* Explicit entry, never a dylib constructor. No framework hello or board
 * lookup that would itself access Android clipboard data on app startup. */
int ioswine_start_pasted(int (*accept_peer)(int), const char *socket_path) {
    @autoreleasepool {
        const char *enable = getenv(IWPB_ENV_ENABLE);
        if (!enable || strcmp(enable, "1") || !accept_peer || listener || pastedLookup() != 1102 ||
            !pasted_bridge_init_from_env(&configuration, enable, socket_path, IWPB_DEFAULT_TIMEOUT_MS)) return 0;
        configuration.client.accept_peer = accept_peer;
        static IOSWinePastedListener *delegate;
        delegate = [IOSWinePastedListener new];
        listener = [[NSXPCListener alloc] initWithMachServiceName:@"com.apple.pasteboard.pasted"];
        [listener setDelegate:delegate];
        [listener resume];
        NSDate *end = [NSDate dateWithTimeIntervalSinceNow:5];
        int kr;
        while ((kr = pastedLookup()) == 1102 && end.timeIntervalSinceNow > 0) {
            [[NSRunLoop currentRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.02]];
        }
        if (!kr) return 1;
        [listener invalidate];
        listener = nil;
        delegate = nil;
        return 0;
    }
}
