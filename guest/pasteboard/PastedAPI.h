/* SDK-free declarations for the pinned guest. The exported XPC interface comes
 * from Pasteboard.framework, including Apple's extended block signatures. */
#define nil ((id)0)
typedef _Bool BOOL;
#define YES ((BOOL)1)
#define NO ((BOOL)0)
typedef unsigned long NSUInteger;
@class NSData;
__attribute__((objc_root_class)) @interface NSObject { Class isa; }
+ (instancetype)alloc;
+ (instancetype)new;
+ (Class)class;
- (BOOL)isKindOfClass:(Class)cls;
@end
@interface NSString : NSObject
@property(readonly) NSUInteger length;
- (instancetype)initWithData:(NSData *)data encoding:(NSUInteger)encoding;
- (NSData *)dataUsingEncoding:(NSUInteger)encoding;
- (BOOL)isEqualToString:(NSString *)other;
- (NSString *)stringByAppendingString:(NSString *)suffix;
@end
@interface NSUUID : NSObject
+ (instancetype)UUID;
@property(readonly) NSString *UUIDString;
@end
@interface NSDate : NSObject
+ (instancetype)dateWithTimeIntervalSinceNow:(double)seconds;
@property(readonly) double timeIntervalSinceNow;
@end
@interface NSRunLoop : NSObject
+ (instancetype)currentRunLoop;
- (void)runUntilDate:(NSDate *)date;
@end

@class NSError, NSXPCInterface, NSXPCConnection, NSXPCListenerEndpoint;
@class UISPasteSharingToken, BKSHIDEventAuthenticationMessage, PBLoadRequestContext;
@class PBSecurityScopedURLWrapper, PBResponseMetadata;
@class NSSet, NSDictionary, UISSlotStyle, PBPasteButtonTag, UISSlotRemoteContent;

@interface NSObject (PastedEquality)
- (BOOL)isEqual:(id)other;
@end
@interface NSArray : NSObject
+ (instancetype)arrayWithObjects:(const id *)objects count:(NSUInteger)cnt;
@property(readonly) NSUInteger count;
- (id)objectAtIndexedSubscript:(NSUInteger)index;
- (BOOL)containsObject:(id)object;
@end
@interface NSData : NSObject
+ (instancetype)dataWithBytes:(const void *)bytes length:(NSUInteger)length;
@property(readonly) const void *bytes;
@property(readonly) NSUInteger length;
@end
@interface NSError : NSObject
@property(readonly) long code;
@end
@interface NSURL : NSObject
+ (instancetype)URLWithString:(NSString *)str;
+ (instancetype)URLWithString:(NSString *)str relativeToURL:(NSURL *)base;
@property(readonly) NSString *host;
@property(readonly) NSString *absoluteString;
@end
@interface NSPropertyListSerialization : NSObject
+ (NSData *)dataWithPropertyList:(id)list format:(NSUInteger)format options:(NSUInteger)options error:(NSError **)error;
+ (id)propertyListWithData:(NSData *)data options:(NSUInteger)options format:(NSUInteger *)format error:(NSError **)error;
@end
@interface NSXPCListener : NSObject
- (instancetype)initWithMachServiceName:(NSString *)name;
- (void)setDelegate:(id)delegate;
- (void)resume;
- (void)invalidate;
@end
@interface NSXPCConnection : NSObject
- (instancetype)initWithListenerEndpoint:(NSXPCListenerEndpoint *)endpoint;
@property(readonly) int processIdentifier;
- (void)setExportedInterface:(NSXPCInterface *)interface;
- (void)setExportedObject:(id)object;
- (void)setInvalidationHandler:(void (^)(void))handler;
- (void)setRemoteObjectInterface:(NSXPCInterface *)interface;
- (id)synchronousRemoteObjectProxyWithErrorHandler:(void (^)(NSError *))errorHandler;
- (void)resume;
- (void)invalidate;
@end

@interface PBItem : NSObject
+ (instancetype)itemWithData:(NSData *)data type:(NSString *)type;
- (void)addDataRepresentationType:(NSString *)type
                           loader:(id (^)(void (^completion)(NSData *, NSError *)))loader;
@property(readonly) NSArray *availableTypes;
- (NSUInteger)visibilityForType:(NSString *)type;
- (NSUInteger)preferredRepresentationForType:(NSString *)type;
@end
@interface PBItemCollection : NSObject
- (instancetype)initWithItems:(NSArray *)items;
@property(nonatomic,copy) NSString *name;
@property(nonatomic, getter=isPersistent) BOOL persistent;
@property(nonatomic) long changeCount;
@property(readonly) NSArray *items;
@property(readonly, getter=isLocalOnly) BOOL localOnly;
@property(readonly) NSDate *expirationDate;
@property(readonly) long originatorDataOwner;
- (BOOL)isDeviceLockedPasteboard;
- (BOOL)isOrWasRemote;
@property(nonatomic,copy) NSUUID *UUID;
@end
@interface PBLoadRequestContext : NSObject
@property(readonly) UISPasteSharingToken *pasteSharingToken;
@end
@interface PBSaveResponse : NSObject
- (instancetype)initWithNotificationState:(unsigned long long)state changeCount:(long)count
                             sharingToken:(UISPasteSharingToken *)token;
@end
@interface PBServerConnection : NSObject
+ (instancetype)defaultConnection;
- (void)helloCompletionBlock:(void (^)(void))reply;
- (PBItemCollection *)localGeneralPasteboardWithAuthenticationBlock:(BKSHIDEventAuthenticationMessage *(^)(void))auth
                                                     dataOwnerBlock:(long (^)(void))owner error:(NSError **)error;
@end

extern NSString *const PBGeneralPasteboardName;
NSXPCInterface *PBNewClientToServerXPCInterface(void);
NSXPCInterface *PBNewDataProviderXPCInterface(void);
NSError *PBNotAuthorizedError(NSError *underlying);
NSError *PBPasteboardNameNotAvailableError(NSString *name, NSError *underlying);

/* Type outgoing sends without emitting a replacement PBDataProviderProtocol. */
@protocol IOSWineProviderProxy
- (void)helloCompletionBlock:(void (^)(void))reply;
- (void)loadRepresentationForItemAtIndex:(NSUInteger)index type:(NSString *)type
                        completionBlock:(void (^)(NSData *, PBSecurityScopedURLWrapper *, NSError *, NSUUID *))reply;
- (void)callCleanupBlockWithUUID:(NSUUID *)uuid;
@end

int getpid(void);
char *getenv(const char *);
int strcmp(const char *, const char *);
typedef unsigned int mach_port_t;
extern mach_port_t bootstrap_port, mach_task_self_;
int bootstrap_look_up(mach_port_t, const char *, mach_port_t *);
int mach_port_deallocate(mach_port_t, mach_port_t);
