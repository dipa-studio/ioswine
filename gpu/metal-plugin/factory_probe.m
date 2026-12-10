/* Separate test executable; neither factory is defined by or called from the bundle. */
#define nil ((id)0)
typedef struct { unsigned long x, y, z; } Origin;
typedef struct { unsigned long width, height, depth; } Size;
typedef struct { Origin origin; Size size; } Region;
typedef struct { unsigned long size, align; } SizeAndAlign;

typedef struct { double red, green, blue, alpha; } ClearColor;
typedef void (*IMP)(void);

@interface NSObject
+ (instancetype)alloc;
- (instancetype)init;
- (_Bool)isEqual:(id)object;
- (_Bool)respondsToSelector:(SEL)selector;
- (IMP)methodForSelector:(SEL)selector;
@end
@interface NSString : NSObject
@end
@interface NSError : NSObject
- (long)code;
@end
@interface NSArray : NSObject
- (unsigned long)count;
- (id)objectAtIndexedSubscript:(unsigned long)index;
@end
@interface NSMutableDictionary : NSObject
- (unsigned long)count;
- (id)objectForKey:(id)key;
- (void)setObject:(id)object forKey:(id)key;
@end
@interface MTLTextureDescriptor : NSObject
+ (instancetype)texture2DDescriptorWithPixelFormat:(unsigned long)format width:(unsigned long)width
                                            height:(unsigned long)height mipmapped:(_Bool)mipmapped;
- (void)setUsage:(unsigned long)usage;
- (void)setStorageMode:(unsigned long)mode;
@end
@interface MTLRenderPassColorAttachmentDescriptor : NSObject
- (void)setTexture:(id)texture;
- (void)setLoadAction:(unsigned long)action;
- (void)setStoreAction:(unsigned long)action;
- (void)setClearColor:(ClearColor)color;
@end
@interface MTLRenderPassColorAttachmentDescriptorArray : NSObject
- (MTLRenderPassColorAttachmentDescriptor *)objectAtIndexedSubscript:(unsigned long)index;
@end
@interface MTLRenderPassDescriptor : NSObject
+ (instancetype)renderPassDescriptor;
- (MTLRenderPassColorAttachmentDescriptorArray *)colorAttachments;
@end
@interface MTLRenderPipelineDescriptor : NSObject
@end
@interface MTLFunctionConstantValues : NSObject
- (void)setConstantValue:(const void *)value type:(unsigned long)type atIndex:(unsigned long)index;
@end
@interface MTLFunctionDescriptor : NSObject
+ (instancetype)functionDescriptor;
- (void)setName:(NSString *)name;
- (void)setConstantValues:(MTLFunctionConstantValues *)values;
@end
@interface Buffer : NSObject
- (id)heap;
- (unsigned long)heapOffset;
- (void *)contents;
- (unsigned long)length;
- (unsigned long)allocatedSize;
- (unsigned long)storageMode;
- (unsigned long)cpuCacheMode;
- (unsigned long)hazardTrackingMode;
- (unsigned long)setPurgeableState:(unsigned long)state;
- (id)newTextureWithDescriptor:(MTLTextureDescriptor *)desc offset:(unsigned long)offset
                   bytesPerRow:(unsigned long)bytesPerRow;
@end
@interface Texture : NSObject
- (id)heap;
- (unsigned long)heapOffset;
- (Buffer *)buffer;
- (id)rootResource;
- (unsigned long)bufferOffset;
- (unsigned long)bufferBytesPerRow;
- (unsigned long)pixelFormat;
- (unsigned long)width;
- (unsigned long)height;
- (unsigned long)setPurgeableState:(unsigned long)state;
- (void)replaceRegion:(Region)region mipmapLevel:(unsigned long)level withBytes:(const void *)bytes
          bytesPerRow:(unsigned long)bytesPerRow;
- (void)getBytes:(void *)bytes bytesPerRow:(unsigned long)bytesPerRow fromRegion:(Region)region
     mipmapLevel:(unsigned long)level;
@end
@interface RenderEncoder : NSObject
- (void)endEncoding;
- (void)setDepthStencilState:(id)state;
- (void)setStencilReferenceValue:(unsigned int)value;
- (void)drawPrimitives:(unsigned long)type vertexStart:(unsigned long)start vertexCount:(unsigned long)count
         instanceCount:(unsigned long)instanceCount;
- (void)drawIndexedPrimitives:(unsigned long)type indexCount:(unsigned long)indexCount
                    indexType:(unsigned long)indexType indexBuffer:(id)indexBuffer
            indexBufferOffset:(unsigned long)indexBufferOffset instanceCount:(unsigned long)instanceCount;
- (void)doesNotExistSelectorProbe;
@end
@interface CommandBuffer : NSObject
- (void)enqueue;
- (void)addScheduledHandler:(void (^)(id))block;
- (void)addCompletedHandler:(void (^)(id))block;
- (void)commit;
- (_Bool)commitAndWaitUntilSubmitted;
- (void)waitUntilCompleted;
- (unsigned long)status;
- (NSError *)error;
- (_Bool)retainedReferences;
- (void)setErrorOptions:(unsigned long)options;
- (unsigned long)errorOptions;
- (void)setProtectionOptions:(unsigned long)options;
- (unsigned long)protectionOptions;
- (void)setResponsibleTaskIDs:(const unsigned int *)ids count:(unsigned int)count;
- (NSMutableDictionary *)userDictionary;
- (RenderEncoder *)renderCommandEncoderWithDescriptor:(MTLRenderPassDescriptor *)desc;
@end
@interface Library : NSObject
- (instancetype)initWithDevice:(id)device handle:(unsigned int)handle
                      airBytes:(const void *)bytes length:(unsigned long)length;
- (NSArray *)functionNames;
- (id)newFunctionWithName:(NSString *)name constantValues:(id)values error:(NSError **)error;
- (id)newFunctionWithDescriptor:(MTLFunctionDescriptor *)desc error:(NSError **)error;
- (void)newFunctionWithDescriptor:(MTLFunctionDescriptor *)desc
                completionHandler:(void (^)(id, NSError *))handler;
@end
@interface HeapDescriptor : NSObject
- (void)setSize:(unsigned long)n;
- (void)setStorageMode:(unsigned long)mode;
- (void)setType:(unsigned long)type;
@end
@interface Heap : NSObject
- (Buffer *)newBufferWithLength:(unsigned long)n options:(unsigned long)o;
- (Buffer *)newBufferWithLength:(unsigned long)n options:(unsigned long)o offset:(unsigned long)offset;
- (Texture *)newTextureWithDescriptor:(MTLTextureDescriptor *)desc;
- (Texture *)newTextureWithDescriptor:(MTLTextureDescriptor *)desc offset:(unsigned long)offset;
- (unsigned long)usedSize;
- (unsigned long)maxAvailableSizeWithAlignment:(unsigned long)align;
@end
@interface Device : NSObject
- (_Bool)supportsFeatureSet:(unsigned long)set;
- (Heap *)newHeapWithDescriptor:(HeapDescriptor *)desc;
- (unsigned long long)registryID;
- (unsigned long long)minimumLinearTextureAlignmentForPixelFormat:(unsigned long long)format;
- (unsigned long long)minimumTextureBufferAlignmentForPixelFormat:(unsigned long long)format;
- (unsigned long)sharedMemorySize;
- (unsigned long)dedicatedMemorySize;
- (SizeAndAlign)heapTextureSizeAndAlignWithDescriptor:(MTLTextureDescriptor *)desc;
- (id)newCommandQueue;
- (Buffer *)newBufferWithLength:(unsigned long)length options:(unsigned long)options;
- (Buffer *)newBufferWithBytesNoCopy:(void *)pointer length:(unsigned long)length options:(unsigned long)options
                         deallocator:(void (^)(void *, unsigned long))deallocator;
- (Texture *)newTextureWithDescriptor:(MTLTextureDescriptor *)desc;
- (id)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)desc options:(unsigned long)options
                                reflection:(id *)reflection error:(NSError **)error;
- (void)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)desc
                           completionHandler:(void (^)(id, NSError *))handler;
- (void)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)desc options:(unsigned long)options
                           completionHandler:(void (^)(id, id, NSError *))handler;
@end
@interface Queue : NSObject
- (Device *)device;
- (unsigned long long)getGPUPriority;
- (unsigned long long)getBackgroundGPUPriority;
- (_Bool)setGPUPriority:(unsigned long long)value;
- (_Bool)setGPUPriority:(unsigned long long)value offset:(unsigned short)offset;
- (_Bool)setBackgroundGPUPriority:(unsigned long long)value;
- (_Bool)setBackgroundGPUPriority:(unsigned long long)value offset:(unsigned short)offset;
- (CommandBuffer *)commandBufferWithDescriptor:(id)desc;
- (CommandBuffer *)commandBufferWithUnretainedReferences;
- (void)finish;
@end
extern NSArray *MTLCopyAllDevices(void) __attribute__((ns_returns_retained));
extern Device *MTLCreateSystemDefaultDevice(void) __attribute__((ns_returns_retained));
extern const char *object_getClassName(id obj);
extern Class objc_lookUpClass(const char *name);
extern char *getenv(const char *key);
extern void *malloc(unsigned long size), free(void *p), *memset(void *p, int c, unsigned long n);
extern int pthread_create(void **thread, const void *attr, void *(*start)(void *), void *arg);
extern int pthread_join(void *thread, void **retval);
extern int printf(const char *, ...), strcmp(const char *, const char *), memcmp(const void *, const void *, unsigned long);

static int checkQueueAndAlignment(Device *device) {
    if (![device supportsFeatureSet:5] || [device supportsFeatureSet:18]) return 0;
    Queue *queue = [device newCommandQueue], *other = [device newCommandQueue];
    if (!queue || !other || queue == other || queue.device != device || other.device != device) return 0;
    if ([queue getGPUPriority] != 1 || [queue getBackgroundGPUPriority] != 3 ||
        ![queue setGPUPriority:1] || ![queue setGPUPriority:1 offset:0] ||
        ![queue setBackgroundGPUPriority:3] || ![queue setBackgroundGPUPriority:3 offset:0]) return 0;
    /* A fixed-priority backend mustn't claim an effective scheduling change. */
    if ([queue setGPUPriority:2] || [queue setGPUPriority:2 offset:1] ||
        [queue setBackgroundGPUPriority:1] || [queue setBackgroundGPUPriority:1 offset:1] ||
        [queue setGPUPriority:0x100000001ull] || [queue setBackgroundGPUPriority:0x100000003ull]) return 0;
    if ([queue getGPUPriority] != 1 || [queue getBackgroundGPUPriority] != 3 ||
        [other getGPUPriority] != 1 || [other getBackgroundGPUPriority] != 3) return 0;
    const unsigned long long formats[] = {70, 80}; /* RGBA8Unorm, BGRA8Unorm */
    for (unsigned i = 0; i < sizeof(formats)/sizeof(formats[0]); ++i) {
        unsigned long long linear = [device minimumLinearTextureAlignmentForPixelFormat:formats[i]];
        if (!linear || (linear & (linear - 1)) ||
            [device minimumTextureBufferAlignmentForPixelFormat:formats[i]] != linear) return 0;
    }
    if (![device sharedMemorySize] || [device dedicatedMemorySize] != 0) return 0;
    int schedSeen = 0, compSeen = 0, orderOk = 0;
    int *pSched = &schedSeen, *pComp = &compSeen, *pOrder = &orderOk;
    CommandBuffer *cmd = [queue commandBufferWithDescriptor:nil];
    if (!cmd || ![cmd retainedReferences]) return 0;
    [cmd setErrorOptions:1];
    if ([cmd errorOptions] != 1) return 0;
    [cmd enqueue];
    [cmd addScheduledHandler:^(id cb) { (void)cb; ++(*pSched); }];
    [cmd addCompletedHandler:^(id cb) { (void)cb; if (*pSched == 1) *pOrder = 1; ++(*pComp); }];
    if (![cmd commitAndWaitUntilSubmitted]) return 0;
    [cmd waitUntilCompleted];
    [queue finish];
    if (cmd.status != 4 || schedSeen != 1 || compSeen != 1 || !orderOk) return 0;
    CommandBuffer *unretained = [queue commandBufferWithUnretainedReferences];
    if (!unretained || [unretained retainedReferences]) return 0;
    return 1;
}

static int checkHeap(Device *device) {
    HeapDescriptor *descriptor = [[objc_lookUpClass("MTLHeapDescriptor") alloc] init];
    [descriptor setSize:256]; [descriptor setStorageMode:0];
    MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:70 width:4 height:4 mipmapped:0];
    [desc setStorageMode:0];
    for (unsigned type = 0; type < 2; ++type) {
        [descriptor setType:type];
        Heap *heap = [device newHeapWithDescriptor:descriptor];
        @autoreleasepool {
            __attribute__((objc_precise_lifetime)) Buffer *b = type ? [heap newBufferWithLength:65 options:0 offset:0] : [heap newBufferWithLength:65 options:0];
            __attribute__((objc_precise_lifetime)) Texture *t = type ? [heap newTextureWithDescriptor:desc offset:128] : [heap newTextureWithDescriptor:desc];
            if (!heap || !b || !t || b.heap != heap || t.heap != heap || b.heapOffset || t.heapOffset != 128 ||
                heap.usedSize != 129 || [heap maxAvailableSizeWithAlignment:64] != 64) return 0;
            unsigned pixel = 0x44332211, readback = 0;
            Region r = {{0,0,0},{1,1,1}};
            [t replaceRegion:r mipmapLevel:0 withBytes:&pixel bytesPerRow:4];
            [t getBytes:&readback bytesPerRow:4 fromRegion:r mipmapLevel:0];
            if (readback != pixel || !b.contents) return 0;
        }
        if (heap.usedSize || [heap maxAvailableSizeWithAlignment:64] != 256) return 0;
    }
    return 1;
}
static int checkBufferNoCopyAndTexture(Device *device) {
    const unsigned long len = 512;
    unsigned char *raw = malloc(len);
    if (!raw) return 0;
    memset(raw, 0x5a, len);
    int deallocCount = 0;
    void *deallocPtr = 0;
    unsigned long deallocLen = 0;
    int *pCount = &deallocCount;
    void **pPtr = &deallocPtr;
    unsigned long *pLen = &deallocLen;

    /* Invalid options (Private = 0x20) or NULL pointer must fail without calling deallocator. */
    if ([device newBufferWithBytesNoCopy:raw length:len options:0x20 deallocator:^(void *p, unsigned long n) {
            (void)p; (void)n; ++(*pCount);
        }] != nil) { free(raw); return 0; }
    if ([device newBufferWithBytesNoCopy:0 length:len options:0 deallocator:^(void *p, unsigned long n) {
            (void)p; (void)n; ++(*pCount);
        }] != nil) { free(raw); return 0; }
    if (deallocCount != 0) { free(raw); return 0; }

    /* Valid NoCopy buffer with deallocator + R8Unorm linear buffer texture (IconRendering path). */
    @autoreleasepool {
        Buffer *buf = [device newBufferWithBytesNoCopy:raw length:len options:0
                                           deallocator:^(void *p, unsigned long n) {
            *pPtr = p; *pLen = n; ++(*pCount);
        }];
        if (!buf || buf.contents != raw || buf.length != len || buf.allocatedSize != len ||
            buf.storageMode != 0 || buf.cpuCacheMode != 0 || buf.hazardTrackingMode != 0 ||
            [buf setPurgeableState:3] != 2) { free(raw); return 0; }
        MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:10 width:8 height:4 mipmapped:0];
        [desc setStorageMode:0];
        [desc setUsage:1];
        SizeAndAlign sa = [device heapTextureSizeAndAlignWithDescriptor:desc];
        if (sa.size != 32 || !sa.align) { free(raw); return 0; }
        Texture *tex = [buf newTextureWithDescriptor:desc offset:64 bytesPerRow:64];
        if (!tex || tex.buffer != buf || tex.rootResource != buf || tex.bufferOffset != 64 ||
            tex.bufferBytesPerRow != 64 || tex.pixelFormat != 10 || tex.width != 8 || tex.height != 4 ||
            [tex setPurgeableState:3] != 2) { free(raw); return 0; }
        const unsigned char patch[4] = {1, 2, 3, 4};
        unsigned char out[4] = {0};
        Region r = {{2, 1, 0}, {2, 2, 1}};
        [tex replaceRegion:r mipmapLevel:0 withBytes:patch bytesPerRow:2];
        [tex getBytes:out bytesPerRow:2 fromRegion:r mipmapLevel:0];
        if (memcmp(out, patch, 4) != 0 || raw[64 + 64 + 2] != 1 || raw[64 + 128 + 3] != 4) { free(raw); return 0; }
        if (deallocCount != 0) { free(raw); return 0; }
    }
    if (deallocCount != 1 || deallocPtr != raw || deallocLen != len) { free(raw); return 0; }

    /* Valid NoCopy buffer with nil deallocator must not crash or free raw. */
    @autoreleasepool {
        Buffer *noDealloc = [device newBufferWithBytesNoCopy:raw length:len options:0 deallocator:nil];
        if (!noDealloc || noDealloc.contents != raw) { free(raw); return 0; }
    }
    free(raw);
    return 1;
}

typedef struct {
    void *queue;
    int ok;
} CommitJob;

static void *commitWorker(void *arg) {
    CommitJob *job = arg;
    @autoreleasepool {
        Queue *q = (__bridge Queue *)job->queue;
        CommandBuffer *inner = [q commandBufferWithDescriptor:nil];
        if (inner) {
            [inner commit];
            [inner waitUntilCompleted];
            job->ok = (inner.status == 4 && inner.error == nil);
        }
    }
    return 0;
}

static MTLRenderPassDescriptor *makeClearPass(Texture *rt, ClearColor color) {
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    MTLRenderPassColorAttachmentDescriptor *att = rpd.colorAttachments[0];
    [att setTexture:rt];
    [att setLoadAction:2];  /* MTLLoadActionClear */
    [att setStoreAction:1]; /* MTLStoreActionStore */
    [att setClearColor:color];
    return rpd;
}

static void copyBytes(unsigned char *dst, const void *src, unsigned long n) {
    const unsigned char *s = src;
    for (unsigned long i = 0; i < n; ++i) {
        dst[i] = s[i];
        __asm__ volatile("" : "+r"(i));
    }
}

static unsigned long writeMtlbGroup(unsigned char *dst, const char *name, unsigned long nlen) {
    unsigned long gsize = 4 + 7 + (6 + nlen) + 4;
    dst[0] = (unsigned char)gsize; dst[1] = (unsigned char)(gsize >> 8);
    dst[2] = dst[3] = 0;
    copyBytes(dst + 4, "TYPE", 4);
    dst[8] = 1; dst[9] = 0; dst[10] = 0;
    copyBytes(dst + 11, "NAME", 4);
    dst[15] = (unsigned char)nlen; dst[16] = 0;
    copyBytes(dst + 17, name, nlen);
    copyBytes(dst + 17 + nlen, "ENDT", 4);
    return gsize;
}

#define PROBE_FAIL() do { printf("MetalFactory: checkSelectorsAndHandlers failed at line %d\n", __LINE__); return 0; } while (0)
static int checkSelectorsAndHandlers(Device *device) {
    Queue *queue = [device newCommandQueue];
    if (!queue) PROBE_FAIL();

    /* 1. userDictionary, protectionOptions, setResponsibleTaskIDs:count:, and lock-free callbacks. */
    CommandBuffer *cb1 = [queue commandBufferWithDescriptor:nil];
    CommandBuffer *cb2 = [queue commandBufferWithDescriptor:nil];
    if (!cb1 || !cb2) PROBE_FAIL();
    NSMutableDictionary *d1 = [cb1 userDictionary];
    NSMutableDictionary *d2 = [cb2 userDictionary];
    if (!d1 || !d2 || d1 == d2 || [cb1 userDictionary] != d1 || d1.count != 0) PROBE_FAIL();
    [d1 setObject:@"coreimage" forKey:@"stage"];
    if (d1.count != 1 || d2.count != 0 || ![[[cb1 userDictionary] objectForKey:@"stage"] isEqual:@"coreimage"])
        PROBE_FAIL();

    const unsigned int taskIDs[2] = {101u, 202u};
    [cb1 setResponsibleTaskIDs:taskIDs count:2];
    [cb1 setResponsibleTaskIDs:0 count:0];
    if ([cb1 protectionOptions] != 0) PROBE_FAIL();

    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:80 width:4 height:4 mipmapped:0];
    [td setStorageMode:0];
    [td setUsage:4]; /* MTLTextureUsageRenderTarget */
    Texture *rt = [device newTextureWithDescriptor:td];
    if (!rt) PROBE_FAIL();
    unsigned char sentinel[64], readback[64];
    memset(sentinel, 0x5a, sizeof(sentinel));
    Region full = {{0, 0, 0}, {4, 4, 1}};
    [rt replaceRegion:full mipmapLevel:0 withBytes:sentinel bytesPerRow:16];

    /* Protected options must fail on commit without running the clear pass unprotected. */
    int protSched = 0, protComp = 0;
    int *pProtSched = &protSched, *pProtComp = &protComp;
    CommandBuffer *protCb = [queue commandBufferWithDescriptor:nil];
    [protCb setProtectionOptions:1];
    if ([protCb protectionOptions] != 1) PROBE_FAIL();
    RenderEncoder *protEnc = [protCb renderCommandEncoderWithDescriptor:makeClearPass(rt, (ClearColor){0, 1, 0, 1})];
    if (!protEnc) PROBE_FAIL();
    [protEnc endEncoding];
    [protCb addScheduledHandler:^(id cb) { (void)cb; ++(*pProtSched); }];
    [protCb addCompletedHandler:^(id cb) { (void)cb; ++(*pProtComp); }];
    if ([protCb commitAndWaitUntilSubmitted]) PROBE_FAIL();
    [protCb waitUntilCompleted];
    if (protCb.status != 5 || !protCb.error || protSched != 1 || protComp != 1) PROBE_FAIL();
    memset(readback, 0, sizeof(readback));
    [rt getBytes:readback bytesPerRow:16 fromRegion:full mipmapLevel:0];
    if (memcmp(readback, sentinel, sizeof(sentinel)) != 0) PROBE_FAIL();

    /* Resetting protectionOptions to 0 before commit allows normal execution;
     * joining a thread that commits on the same device inside scheduled/completed
     * handlers verifies handlers run outside the device lock. */
    [cb1 setProtectionOptions:1];
    [cb1 setProtectionOptions:0];
    if ([cb1 protectionOptions] != 0) PROBE_FAIL();
    RenderEncoder *enc1 = [cb1 renderCommandEncoderWithDescriptor:makeClearPass(rt, (ClearColor){0, 1, 0, 1})];
    if (!enc1) PROBE_FAIL();
    [enc1 endEncoding];
    int schedJoinOk = 0, compJoinOk = 0;
    int *pSchedJoin = &schedJoinOk, *pCompJoin = &compJoinOk;
    void *rawQueue = (__bridge void *)queue;
    [cb1 addScheduledHandler:^(id cb) {
        (void)cb;
        CommitJob job = {rawQueue, 0};
        void *th = 0;
        if (!pthread_create(&th, 0, commitWorker, &job) && !pthread_join(th, 0) && job.ok)
            *pSchedJoin = 1;
    }];
    [cb1 addCompletedHandler:^(id cb) {
        (void)cb;
        CommitJob job = {rawQueue, 0};
        void *th = 0;
        if (!pthread_create(&th, 0, commitWorker, &job) && !pthread_join(th, 0) && job.ok)
            *pCompJoin = 1;
    }];
    [cb1 commit];
    [cb1 waitUntilCompleted];
    if (cb1.status != 4 || cb1.error != nil || !schedJoinOk || !compJoinOk) PROBE_FAIL();
    [rt getBytes:readback bytesPerRow:16 fromRegion:full mipmapLevel:0];
    if (memcmp(readback, (const unsigned char[]){0, 255, 0, 255}, 4) != 0) PROBE_FAIL();

    /* 2. RenderBox DirectRenderCommandEncoder::reset IMP lookups and direct calls. */
    SEL selScissor = @selector(setScissorRect:);
    SEL selDSS = @selector(setDepthStencilState:);
    SEL selSRef = @selector(setStencilReferenceValue:);
    SEL selDraw = @selector(drawPrimitives:vertexStart:vertexCount:instanceCount:);
    SEL selDrawIdx = @selector(drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:instanceCount:);
    CommandBuffer *rbOk = [queue commandBufferWithDescriptor:nil];
    RenderEncoder *rbEnc = [rbOk renderCommandEncoderWithDescriptor:makeClearPass(rt, (ClearColor){0, 0, 1, 1})];
    if (!rbEnc || ![rbEnc respondsToSelector:selScissor] || ![rbEnc respondsToSelector:selDSS] ||
        ![rbEnc respondsToSelector:selSRef] || ![rbEnc respondsToSelector:selDraw] ||
        ![rbEnc respondsToSelector:selDrawIdx]) PROBE_FAIL();
    IMP fwd = [rbEnc methodForSelector:@selector(doesNotExistSelectorProbe)];
    IMP impScissor = [rbEnc methodForSelector:selScissor];
    IMP impDSS = [rbEnc methodForSelector:selDSS];
    IMP impSRef = [rbEnc methodForSelector:selSRef];
    IMP impDraw = [rbEnc methodForSelector:selDraw];
    IMP impDrawIdx = [rbEnc methodForSelector:selDrawIdx];
    if (!impScissor || !impDSS || !impSRef || !impDraw || !impDrawIdx ||
        impScissor == fwd || impDSS == fwd || impSRef == fwd || impDraw == fwd || impDrawIdx == fwd) PROBE_FAIL();

    typedef void (*SetDSSFn)(id, SEL, id);
    typedef void (*SetSRefFn)(id, SEL, unsigned int);
    typedef void (*DrawInstFn)(id, SEL, unsigned long, unsigned long, unsigned long, unsigned long);
    typedef void (*DrawIdxFn)(id, SEL, unsigned long, unsigned long, unsigned long, id, unsigned long, unsigned long);
    ((SetDSSFn)impDSS)(rbEnc, selDSS, nil);
    ((SetSRefFn)impSRef)(rbEnc, selSRef, 0x2au);
    ((DrawInstFn)impDraw)(rbEnc, selDraw, 3, 0, 3, 0); /* instanceCount == 0 no-op */
    [rbEnc endEncoding];
    [rbOk commit];
    [rbOk waitUntilCompleted];
    if (rbOk.status != 4 || rbOk.error != nil) PROBE_FAIL();

    /* instanceCount == 1 delegates to 3-arg draw (missing pipeline fails cleanly);
     * instanceCount > 1 and indexed draws fail command buffer cleanly. */
    for (unsigned step = 0; step < 3; ++step) {
        CommandBuffer *badCb = [queue commandBufferWithDescriptor:nil];
        RenderEncoder *badEnc = [badCb renderCommandEncoderWithDescriptor:makeClearPass(rt, (ClearColor){0, 0, 0, 1})];
        Buffer *idxBuf = [device newBufferWithLength:16 options:0];
        if (!badEnc || !idxBuf) PROBE_FAIL();
        if (step == 0) ((DrawInstFn)impDraw)(badEnc, selDraw, 3, 0, 3, 1);
        else if (step == 1) ((DrawInstFn)impDraw)(badEnc, selDraw, 3, 0, 3, 2);
        else ((DrawIdxFn)impDrawIdx)(badEnc, selDrawIdx, 3, 3, 0, idxBuf, 0, 1);
        [badEnc endEncoding];
        [badCb commit];
        [badCb waitUntilCompleted];
        if (badCb.status != 5 || !badCb.error) PROBE_FAIL();
    }

    /* 3. MTLDevice async pipeline completion handlers & options:reflection:error:. */
    MTLRenderPipelineDescriptor *pdesc = [[MTLRenderPipelineDescriptor alloc] init];
    int psoCalls = 0, psoNil = 0, psoErrOk = 0;
    int *pPsoCalls = &psoCalls, *pPsoNil = &psoNil, *pPsoErrOk = &psoErrOk;
    [device newRenderPipelineStateWithDescriptor:pdesc completionHandler:^(id pso, NSError *err) {
        *pPsoNil = (pso == nil);
        *pPsoErrOk = (err != nil && err.code == 2);
        ++(*pPsoCalls);
    }];
    if (psoCalls != 1 || !psoNil || !psoErrOk) PROBE_FAIL();

    int psoOptCalls = 0, psoOptNil = 0, psoReflNil = 0, psoOptErrOk = 0;
    int *pOptCalls = &psoOptCalls, *pOptNil = &psoOptNil, *pReflNil = &psoReflNil, *pOptErrOk = &psoOptErrOk;
    [device newRenderPipelineStateWithDescriptor:pdesc options:0 completionHandler:^(id pso, id refl, NSError *err) {
        *pOptNil = (pso == nil);
        *pReflNil = (refl == nil);
        *pOptErrOk = (err != nil && err.code == 2);
        ++(*pOptCalls);
    }];
    if (psoOptCalls != 1 || !psoOptNil || !psoReflNil || !psoOptErrOk) PROBE_FAIL();
    id syncRefl = pdesc;
    NSError *syncErr = nil;
    if ([device newRenderPipelineStateWithDescriptor:pdesc options:1 reflection:&syncRefl error:&syncErr] != nil ||
        syncRefl != nil || !syncErr || syncErr.code != 2) PROBE_FAIL();

    /* 4. MTLLibrary functionNames, constantValues error, and async descriptor completionHandler. */
    Class libCls = objc_lookUpClass("IOSwineMetalLibrary");
    if (!libCls) PROBE_FAIL();
    unsigned char mtlb[192];
    memset(mtlb, 0, sizeof(mtlb));
    copyBytes(mtlb, "MTLB", 4);
    mtlb[88] = 2;
    unsigned long cur = 92;
    cur += writeMtlbGroup(mtlb + cur, "vs_main", 8);
    cur += writeMtlbGroup(mtlb + cur, "fs_main", 8);
    mtlb[16] = (unsigned char)cur;
    mtlb[24] = 88;
    mtlb[32] = (unsigned char)((cur - 88) - 4);
    Library *lib = [[libCls alloc] initWithDevice:device handle:0 airBytes:mtlb length:cur];
    if (!lib || lib.functionNames.count != 2 || ![lib.functionNames[0] isEqual:@"vs_main"] ||
        ![lib.functionNames[1] isEqual:@"fs_main"]) PROBE_FAIL();
    MTLFunctionConstantValues *emptyCV = [[MTLFunctionConstantValues alloc] init];
    MTLFunctionConstantValues *specCV = [[MTLFunctionConstantValues alloc] init];
    int cval = 7;
    [specCV setConstantValue:&cval type:29 atIndex:0];
    NSError *fnErr = nil;
    if ([lib newFunctionWithName:@"vs_main" constantValues:specCV error:&fnErr] != nil || !fnErr) PROBE_FAIL();
    fnErr = nil;
    if ([lib newFunctionWithName:@"vs_main" constantValues:emptyCV error:&fnErr] != nil || !fnErr) PROBE_FAIL();
    MTLFunctionDescriptor *fdesc = [MTLFunctionDescriptor functionDescriptor];
    [fdesc setName:@"vs_main"];
    [fdesc setConstantValues:specCV];
    fnErr = nil;
    if ([lib newFunctionWithDescriptor:fdesc error:&fnErr] != nil || !fnErr) PROBE_FAIL();
    int fnCalls = 0, fnNil = 0, fnErrOk = 0;
    int *pFnCalls = &fnCalls, *pFnNil = &fnNil, *pFnErrOk = &fnErrOk;
    [lib newFunctionWithDescriptor:fdesc completionHandler:^(id fn, NSError *err) {
        *pFnNil = (fn == nil);
        *pFnErrOk = (err != nil && err.code == 5);
        ++(*pFnCalls);
    }];
    if (fnCalls != 1 || !fnNil || !fnErrOk) PROBE_FAIL();
    return 1;
}

int main(void) {
    @autoreleasepool {
        NSArray *devices = MTLCopyAllDevices();
        Device *device = MTLCreateSystemDefaultDevice();
        unsigned long count = devices.count;
        const char *name = device ? object_getClassName(device) : "nil";
        int same = count == 1 && devices[0] == device;
        printf("MetalFactory: count=%lu default=%s same=%d registryID=0x%llx\n", count, name, same, device.registryID);
        const char *flag = getenv("IOSWINE_METAL_PLUGIN");
        if (!flag || !*flag || !strcmp(flag, "0")) return !(devices && !count && !device);
        if (!same || strcmp(name, "IOSwineMetalDevice") || !device.registryID) return 1;
        if (!checkQueueAndAlignment(device)) { printf("MetalFactory: queue/alignment FAILED\n"); return 1; }
        if (!checkHeap(device)) { printf("MetalFactory: heap FAILED\n"); return 1; }
        if (!checkBufferNoCopyAndTexture(device)) { printf("MetalFactory: NoCopy/linear texture FAILED\n"); return 1; }
        if (!checkSelectorsAndHandlers(device)) { printf("MetalFactory: selectors/handlers FAILED\n"); return 1; }
        printf("MetalFactory: queue priorities, alignment, NoCopy buffer, linear texture and 23G90 selectors OK\n");
        return 0;
    }
}
