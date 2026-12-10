#import "abi.h"
#include "wire.h"
#include "wire087.h"
#include "heap_ranges.h"
extern bool iw_compile_apple(const char *, size_t, IWBytes *, IWBytes *);

enum { BGRA8Unorm = 80,
       Texture1D = 0, Texture1DArray = 1, Texture2D = 2, Texture2DArray = 3,
       Texture2DMultisample = 4, TextureCube = 5, TextureCubeArray = 6, Texture3D = 7,
       LoadClear = 2, Store = 1,
       MaxTextureDimension = 16384, MaxBufferLength = 256 * 1024 * 1024 };

extern void *dlsym(void *, const char *);
extern Class objc_lookUpClass(const char *);

static void *iw_strip_pac(void *p) {
#if defined(__aarch64__)
    register void *x16 __asm__("x16") = p;
    __asm__(".inst 0xdac143f0" : "+r"(x16)); /* xpaci x16 */
    return x16;
#else
    return p;
#endif
}

static void *iw_dlsym_fn(const char *name) {
    void *p = dlsym((void *)(intptr_t)-2 /* RTLD_DEFAULT */, name);
    return p ? iw_strip_pac(p) : NULL;
}

static bool iw_metal_trace(void) {
    static int cached = -1;
    int v = __atomic_load_n(&cached, __ATOMIC_RELAXED);
    if (v < 0) {
        const char *env = getenv("IOSWINE_METAL_TRACE");
        v = (env && env[0] == '1' && env[1] == '\0') ? 1 : 0;
        __atomic_store_n(&cached, v, __ATOMIC_RELAXED);
    }
    return v != 0;
}

/* Use the canonical protocols in the loaded Metal image. Redeclaring an
 * empty MTLDeviceSPI in a plugin creates a second protocol definition. */
static bool adopt(Class cls, const char *name) {
    Protocol *p = objc_getProtocol(name);
    if (!p) return false;
    if (!class_conformsToProtocol(cls, p)) class_addProtocol(cls, p);
    return class_conformsToProtocol(cls, p);
}

extern long write(int fd, const void *buf, size_t n);
static char *iw_append_str(char *p, char *end, const char *s) {
    while (*s && p < end) *p++ = *s++;
    return p;
}
static char *iw_append_u64(char *p, char *end, uint64_t v) {
    char tmp[24];
    unsigned n = 0;
    do { tmp[n++] = (char)('0' + (v % 10)); v /= 10; } while (v);
    while (n && p < end) *p++ = tmp[--n];
    return p;
}
static void iw_log_kv(const char *tag, const char *const *keys, const uint64_t *vals, unsigned count) {
    char buf[320];
    char *p = buf, *end = buf + sizeof(buf) - 1;
    p = iw_append_str(p, end, "[ioswine-metal] ");
    p = iw_append_str(p, end, tag);
    for (unsigned i = 0; i < count; ++i) {
        p = iw_append_str(p, end, " ");
        p = iw_append_str(p, end, keys[i]);
        p = iw_append_str(p, end, "=");
        p = iw_append_u64(p, end, vals[i]);
    }
    *p++ = '\n';
    (void)write(2, buf, (size_t)(p - buf));
}
static void iw_log_err(const char *tag, const char *stage, const char *detail, const char *helperErr) {
    static uint32_t g_err_logged;
    uint32_t n = __atomic_fetch_add(&g_err_logged, 1, __ATOMIC_RELAXED);
    if (!iw_metal_trace() && n >= 16) return;
    char buf[512];
    char *p = buf, *end = buf + sizeof(buf) - 1;
    p = iw_append_str(p, end, "[ioswine-metal] ");
    p = iw_append_str(p, end, tag);
    if (stage && *stage) {
        p = iw_append_str(p, end, " stage=");
        p = iw_append_str(p, end, stage);
    }
    if (detail && *detail) {
        p = iw_append_str(p, end, " reason=\"");
        p = iw_append_str(p, end, detail);
        p = iw_append_str(p, end, "\"");
    }
    if (helperErr && *helperErr) {
        p = iw_append_str(p, end, " helper=\"");
        p = iw_append_str(p, end, helperErr);
        p = iw_append_str(p, end, "\"");
    }
    *p++ = '\n';
    (void)write(2, buf, (size_t)(p - buf));
}

typedef void (^IWDrawableHandler)(id drawable);
@protocol IWDrawableNotify
@optional
- (void)didScheduledPresent;
- (void)didPresentAtTime:(double)time;
- (double)timePresentCalled;
- (void)setPresentedTime:(double)time;
- (void)setStatus:(NSUInteger)status;
- (NSUInteger)status;
- (void)presentAtTime:(double)time;
- (void)presentAfterMinimumDuration:(double)duration;
- (void)addPresentedHandler:(IWDrawableHandler)block;
- (id)texture;
@end
@protocol IWLayerNotify
@optional
- (id)nextDrawable;
- (NSUInteger)maximumDrawableCount;
- (bool)presentsWithTransaction;
@end

static void iw_fire_drawable_presented(id drawable) {
    if (!drawable) return;
    bool trace = iw_metal_trace();
    if ([drawable respondsToSelector:@selector(didScheduledPresent)])
        [(id<IWDrawableNotify>)drawable didScheduledPresent];
    if ([drawable respondsToSelector:@selector(didPresentAtTime:)]) {
        double t = [drawable respondsToSelector:@selector(timePresentCalled)]
                       ? [(id<IWDrawableNotify>)drawable timePresentCalled]
                       : 0.0;
        if ([drawable respondsToSelector:@selector(setPresentedTime:)])
            [(id<IWDrawableNotify>)drawable setPresentedTime:t];
        if ([drawable respondsToSelector:@selector(setStatus:)])
            [(id<IWDrawableNotify>)drawable setStatus:2];
        if (trace) {
            static const char *const k[] = {"drawable", "status"};
            const uint64_t v[] = {(uint64_t)(uintptr_t)drawable, 2u};
            iw_log_kv("trace-didPresentAtTime", k, v, 2);
        }
        [(id<IWDrawableNotify>)drawable didPresentAtTime:t];
    }
}

static void iw_install_drawable_hooks(void);

static NSError *pluginError(long code, NSString *message) {
    return [NSError errorWithDomain:@"org.ioswine.metal" code:code
                           userInfo:@{ NSLocalizedDescriptionKey: message }];
}

@interface IOSwineMetalDevice : _MTLDevice {
    uint32_t _service;
    uint64_t _registryID;
    IWClient _client;
    NSString *_identity;
    bool _scanoutEnabled, _scanoutConfigured, _caps087, _vertexInput, _mrt;
    uint32_t _scanoutWidth, _scanoutHeight;
  @public
    IW087Caps _caps;
}
@property(readonly) bool remote;
@property(readonly) bool hasExtended087;
@property(readonly) bool hasMultipleRenderTargets;
- (uint32_t)requestWord:(enum IWOpcode)op bytes:(const void *)p length:(size_t)n error:(NSError **)error;
- (uint32_t)requestWordOp:(uint32_t)op bytes:(const void *)p length:(size_t)n error:(NSError **)error;
- (bool)emptyReplyOp:(uint32_t)op bytes:(const void *)p length:(size_t)n;
- (bool)requestBytesOp:(uint32_t)op bytes:(const void *)p length:(size_t)n reply:(IWBytes *)reply;
- (void)releaseHandle:(uint32_t)handle;
- (bool)render:(IWPass)pass draws:(const IWBytes *)draws image:(IWImage)image extended:(bool)extended;
- (bool)sync;
- (bool)configureScanout:(IWPass)pass;
- (bool)configureScanoutWidth:(uint32_t)width height:(uint32_t)height;
- (bool)scanout:(IWPass)pass draws:(const IWBytes *)draws readback:(const IWImage *)image deferred:(uint32_t *)handle;
- (bool)readSnapshot:(uint32_t)handle into:(IWImage)image;
- (void)endScanout;
- (const char *)lastClientError;
@end

@interface IOSwineMetalRemoteObject : _MTLObjectWithLabel
@property(readonly) IOSwineMetalDevice *device;
@property(readonly) uint32_t handle;
- (instancetype)initWithDevice:(IOSwineMetalDevice *)device handle:(uint32_t)handle;
@end
@implementation IOSwineMetalRemoteObject
- (instancetype)initWithDevice:(IOSwineMetalDevice *)device handle:(uint32_t)handle {
    if ((self = [super init])) {
        _device = device;
        _handle = handle;
    }
    return self;
}
- (void)dealloc {
    [_device releaseHandle:_handle];
}
@end
static bool appendLibraryName(const char *name, size_t len, void *ctx) {
    (void)len;
    NSMutableArray *names = (__bridge NSMutableArray *)ctx;
    NSString *str = [NSString stringWithUTF8String:name];
    if (str && ![names containsObject:str]) [names addObject:str];
    return true;
}

@interface IOSwineMetalLibrary : IOSwineMetalRemoteObject {
    NSMutableArray *_functionNames;
    NSString *_overrideTriple;
    bool _shaderValidationEnabled;
}
- (instancetype)initWithDevice:(IOSwineMetalDevice *)device handle:(uint32_t)handle
                      airBytes:(const void *)bytes length:(size_t)length;
@end
@interface IOSwineMetalFunction : _MTLObjectWithLabel
@property(strong) IOSwineMetalLibrary *library;
@property(copy) NSString *name;
@property NSUInteger functionType;
@end
@implementation IOSwineMetalFunction
+ (void)initialize {
    adopt(self, "MTLFunction");
    adopt(self, "MTLFunctionSPI");
    adopt(self, "MTLFunctionImplementation");
}
- (id)device {
    return _library.device;
}
@end
@implementation IOSwineMetalLibrary
+ (void)initialize {
    adopt(self, "MTLLibrary");
    adopt(self, "MTLLibrarySPI");
}
- (instancetype)initWithDevice:(IOSwineMetalDevice *)device handle:(uint32_t)handle
                      airBytes:(const void *)bytes length:(size_t)length {
    if ((self = [super initWithDevice:device handle:handle])) {
        _functionNames = [NSMutableArray new];
        if (bytes && length)
            iw_metallib_names((const uint8_t *)bytes, length, appendLibraryName, (__bridge void *)_functionNames);
    }
    return self;
}
- (instancetype)initWithDevice:(IOSwineMetalDevice *)device handle:(uint32_t)handle {
    return [self initWithDevice:device handle:handle airBytes:NULL length:0];
}
- (NSArray *)functionNames {
    @synchronized(self) {
        return [_functionNames copy];
    }
}
- (IOSwineMetalFunction *)newFunctionWithName:(NSString *)name {
    const char *utf8 = name ? name.UTF8String : NULL;
    size_t n = utf8 ? [name lengthOfBytesUsingEncoding:4] : 0;
    if (!utf8 || !n)
        return nil;
    IWBytes req = {0};
    uint32_t handle = self.handle;
    bool ok = iw_append(&req, &handle, 4) && iw_append(&req, utf8, n);
    uint32_t type = ok && self.device.remote ?
        [self.device requestWord:IW_FUNCTION bytes:req.data length:req.size error:NULL] : 0;
    iw_free(&req);
    if (!type)
        return nil;
    NSString *nameCopy = [name copy];
    @synchronized(self) {
        if (nameCopy && ![_functionNames containsObject:nameCopy])
            [_functionNames addObject:nameCopy];
    }
    IOSwineMetalFunction *fn = [IOSwineMetalFunction new];
    fn.library = self;
    fn.functionType = type;
    fn.name = nameCopy;
    return fn;
}
- (IOSwineMetalFunction *)newFunctionWithName:(NSString *)name constantValues:(id)constantValues
                                        error:(NSError **)error {
    if (!name || !name.UTF8String || ![name lengthOfBytesUsingEncoding:4]) {
        if (error) *error = pluginError(5, @"Function name must not be empty.");
        return nil;
    }
    if (constantValues && ![constantValues isEqual:[MTLFunctionConstantValues new]]) {
        if (error) *error = pluginError(5, @"Metal function specialization constants are unsupported.");
        return nil;
    }
    IOSwineMetalFunction *fn = [self newFunctionWithName:name];
    if (!fn && error)
        *error = pluginError(5, @"Function was not found in the Metal library.");
    return fn;
}
- (void)newFunctionWithName:(NSString *)name constantValues:(id)constantValues
          completionHandler:(IWFunctionCompletionHandler)completionHandler {
    NSError *err = nil;
    IOSwineMetalFunction *fn = [self newFunctionWithName:name constantValues:constantValues error:&err];
    if (completionHandler)
        completionHandler(fn, fn ? nil : (err ?: pluginError(5, @"Failed to create Metal function.")));
}
- (IOSwineMetalFunction *)newFunctionWithDescriptor:(MTLFunctionDescriptor *)descriptor
                                              error:(NSError **)error {
    if (!descriptor) {
        if (error) *error = pluginError(5, @"Function descriptor must not be nil.");
        return nil;
    }
    if ([descriptor isKindOfClass:[MTLIntersectionFunctionDescriptor class]]) {
        if (error) *error = pluginError(5, @"Intersection functions are unsupported.");
        return nil;
    }
    if (descriptor.options & 4 /* MTLFunctionOptionFailOnBinaryArchiveMiss */) {
        if (error) *error = pluginError(5, @"Binary archive function lookup is unsupported.");
        return nil;
    }
    NSString *name = descriptor.name;
    NSString *specialized = descriptor.specializedName;
    if (specialized && (!name || ![specialized isEqual:name])) {
        if (error) *error = pluginError(5, @"Specialized function renaming is unsupported.");
        return nil;
    }
    return [self newFunctionWithName:name constantValues:descriptor.constantValues error:error];
}
- (void)newFunctionWithDescriptor:(MTLFunctionDescriptor *)descriptor
                completionHandler:(IWFunctionCompletionHandler)completionHandler {
    NSError *err = nil;
    IOSwineMetalFunction *fn = [self newFunctionWithDescriptor:descriptor error:&err];
    if (completionHandler)
        completionHandler(fn, fn ? nil : (err ?: pluginError(5, @"Failed to create Metal function.")));
}
/* Remaining 23G90 MTLLibrary/MTLLibrarySPI surface (Spotify calls externFunctionNames):
 * executable libraries without extern functions, bitcode, reflection or serialization. */
- (NSArray *)externFunctionNames { return [NSArray new]; }
- (id)newExternFunctionWithName:(NSString *)name { (void)name; return nil; }
- (NSString *)installName { return nil; }
- (long long)type { return 0; /* MTLLibraryTypeExecutable */ }
- (id)libraryIdentifier { return nil; }
- (id)bitcodeData { return nil; }
- (id)reflectionForFunctionWithName:(NSString *)name { (void)name; return nil; }
- (NSString *)overrideTriple {
    @synchronized(self) { return _overrideTriple; }
}
- (void)setOverrideTriple:(NSString *)triple {
    @synchronized(self) { _overrideTriple = [triple copy]; }
}
- (bool)shaderValidationEnabled { return _shaderValidationEnabled; }
- (void)setShaderValidationEnabled:(bool)enabled { _shaderValidationEnabled = enabled; }
- (IOSwineMetalFunction *)newFunctionWithName:(NSString *)name constantValues:(id)constantValues
                              pipelineLibrary:(id)pipelineLibrary error:(NSError **)error {
    (void)pipelineLibrary;
    return [self newFunctionWithName:name constantValues:constantValues error:error];
}
- (void)newFunctionWithName:(NSString *)name constantValues:(id)constantValues pipelineLibrary:(id)pipelineLibrary
          completionHandler:(IWFunctionCompletionHandler)completionHandler {
    (void)pipelineLibrary;
    [self newFunctionWithName:name constantValues:constantValues completionHandler:completionHandler];
}
- (IOSwineMetalFunction *)newFunctionWithDescriptor:(MTLFunctionDescriptor *)descriptor
                                 destinationArchive:(id)archive error:(NSError **)error {
    (void)archive;
    return [self newFunctionWithDescriptor:descriptor error:error];
}
- (id)newIntersectionFunctionWithDescriptor:(id)descriptor error:(NSError **)error {
    (void)descriptor;
    if (error) *error = pluginError(5, @"Intersection functions are unsupported.");
    return nil;
}
- (void)newIntersectionFunctionWithDescriptor:(id)descriptor completionHandler:(IWFunctionCompletionHandler)handler {
    NSError *err = nil;
    id fn = [self newIntersectionFunctionWithDescriptor:descriptor error:&err];
    if (handler) handler(fn, err);
}
- (bool)serializeToURL:(id)url error:(NSError **)error {
    (void)url;
    if (error) *error = pluginError(5, @"Metal library serialization is unsupported.");
    return false;
}
@end
@interface IOSwineMetalPipeline : IOSwineMetalRemoteObject {
  @public
    uint32_t _colorFormat, _depthFormat, _stencilFormat, _sampleCount;
    uint32_t _extraColors[IW087_MAX_COLORS]; /* slots 1..7 (0 = unused); only with metal-mrt-v1 */
    uint32_t _handle087;
    uint32_t _vertexStreams;
    IOSwineMetalLibrary *_vLib, *_fLib;
    NSString *_vName, *_fName;
    IWBlend _blend;
}
- (uint32_t)ensureHandle087;
@end
@interface IOSwineMetalSampler : IOSwineMetalRemoteObject
@end
@interface IOSwineMetalComputePipelineState : IOSwineMetalRemoteObject {
  @package
    uint32_t _writableTextures[4];
}
@property NSUInteger maxTotalThreadsPerThreadgroup, threadExecutionWidth, staticThreadgroupMemoryLength;
@end
@implementation IOSwineMetalComputePipelineState
+ (void)initialize { adopt(self, "MTLComputePipelineState"); }
@end
@implementation IOSwineMetalSampler
+ (void)initialize { adopt(self, "MTLSamplerState"); }
- (struct MTLResourceID)gpuResourceID { return (struct MTLResourceID){(uint64_t)(uintptr_t)self}; }
- (uint64_t)uniqueIdentifier { return (uint64_t)(uintptr_t)self; }
@end
/* Immutable snapshot of a real MTLDepthStencilDescriptor; no helper handle. */
static IW087Face stencilFace(MTLStencilDescriptor *d) {
    if (!d) return (IW087Face){0, 7, 0, 0, 0, 0xff, 0xff};
    return (IW087Face){1, (uint32_t)d.stencilCompareFunction, (uint32_t)d.stencilFailureOperation,
                       (uint32_t)d.depthFailureOperation, (uint32_t)d.depthStencilPassOperation,
                       d.readMask & 0xff, d.writeMask & 0xff};
}
@interface IOSwineMetalDepthStencilState : _MTLObjectWithLabel {
  @public
    IW087DepthStencil _state;
}
@property(readonly) id device;
@end
@implementation IOSwineMetalDepthStencilState
+ (void)initialize { adopt(self, "MTLDepthStencilState"); }
- (instancetype)initWithDevice:(id)device descriptor:(MTLDepthStencilDescriptor *)d {
    if (!(self = [super init])) return nil;
    _device = device;
    _state = (IW087DepthStencil){(uint32_t)d.depthCompareFunction, d.depthWriteEnabled ? 1u : 0u,
                                 stencilFace(d.frontFaceStencil), stencilFace(d.backFaceStencil)};
    if (_state.depthCompare > 7 || _state.front.compare > 7 || _state.back.compare > 7 ||
        _state.front.stencilFail > 7 || _state.front.depthFail > 7 || _state.front.pass > 7 ||
        _state.back.stencilFail > 7 || _state.back.depthFail > 7 || _state.back.pass > 7)
        return nil;
    self.label = d.label;
    return self;
}
- (struct MTLResourceID)gpuResourceID { return (struct MTLResourceID){(uint64_t)(uintptr_t)self}; }
- (uint64_t)uniqueIdentifier { return (uint64_t)(uintptr_t)self; }
@end
/* Commands execute in command-buffer order on one submission thread, so fences
 * order nothing extra; events record the signaled value for host waits. */
@interface IOSwineMetalFence : _MTLObjectWithLabel
@property(readonly) id device;
@end
@implementation IOSwineMetalFence
+ (void)initialize { adopt(self, "MTLFence"); }
- (instancetype)initWithDevice:(id)device {
    if ((self = [super init])) _device = device;
    return self;
}
@end
@interface IOSwineMetalEvent : _MTLObjectWithLabel {
    NSCondition *_condition;
    uint64_t _value;
}
@property(readonly) id device;
@end
@implementation IOSwineMetalEvent
+ (void)initialize { adopt(self, "MTLEvent"); adopt(self, "MTLSharedEvent"); }
- (instancetype)initWithDevice:(id)device {
    if ((self = [super init])) { _device = device; _condition = [NSCondition new]; }
    return self;
}
- (uint64_t)signaledValue {
    [_condition lock];
    uint64_t v = _value;
    [_condition unlock];
    return v;
}
- (void)setSignaledValue:(uint64_t)value {
    [_condition lock];
    _value = value;
    [_condition broadcast];
    [_condition unlock];
}
- (bool)waitUntilSignaledValue:(uint64_t)value timeoutMS:(uint64_t)timeout {
    (void)timeout; /* signals run synchronously during commit; nothing is pending here */
    return self.signaledValue >= value;
}
- (id)newSharedEventHandle { return nil; }
@end
@implementation IOSwineMetalPipeline
+ (void)initialize {
    adopt(self, "MTLRenderPipelineState");
}
- (void)dealloc {
    if (_handle087) [self.device releaseHandle:_handle087];
}
- (uint32_t)ensureHandle087 {
    @synchronized(self.device) {
        @synchronized(self) {
            if (_handle087) return _handle087;
            if (!self.device.hasExtended087 || !_vLib || !_fLib || !_vName || !_fName) return 0;
            const char *vu = _vName.UTF8String, *fu = _fName.UTF8String;
            size_t vn = vu ? [_vName lengthOfBytesUsingEncoding:4] : 0;
            size_t fn = fu ? [_fName lengthOfBytesUsingEncoding:4] : 0;
            uint32_t blendWords[8] = {_blend.enabled, _blend.srcRGB, _blend.dstRGB, _blend.opRGB,
                                      _blend.srcAlpha, _blend.dstAlpha, _blend.opAlpha, _blend.writeMask};
            IWBytes req = {0};
            uint32_t h = iw087_append_pipeline_req(&req.data, &req.size, &req.capacity, _colorFormat, _depthFormat,
                                                   _stencilFormat, _sampleCount, blendWords, _vLib.handle,
                                                   _fLib.handle, vu, vn, fu, fn)
                             ? [self.device requestWordOp:IW087_PIPELINE bytes:req.data length:req.size error:NULL]
                             : 0;
            iw_free(&req);
            if (h) {
                _handle087 = h;
                _vLib = nil;
                _fLib = nil;
                _vName = nil;
                _fName = nil;
            }
            return _handle087;
        }
    }
}
- (NSUInteger)allocatedSize { return 0; }
- (bool)supportIndirectCommandBuffers { return false; }
- (NSUInteger)maxTotalThreadsPerThreadgroup { return 0; }
- (NSUInteger)imageblockSampleLength { return 0; }
- (long long)shaderValidation { return 0; }
- (struct MTLResourceID)gpuResourceID { return (struct MTLResourceID){(uint64_t)(uintptr_t)self}; }
- (uint64_t)uniqueIdentifier { return (uint64_t)(uintptr_t)self; }
@end

@interface IOSwineMetalCommandQueue : _MTLObjectWithLabel {
    uint64_t _gpuPriority, _backgroundGPUPriority;
}
@property(readonly) IOSwineMetalDevice *device;
- (instancetype)initWithDevice:(IOSwineMetalDevice *)device;
@end

@class IOSwineMetalTexture;
@interface IOSwineMetalHeap : _MTLObjectWithLabel {
    IWHeapRange *_ranges;
    NSUInteger _used, _purgeable;
}
@property(readonly) IOSwineMetalDevice *device;
@property(readonly) NSUInteger size, storageMode, cpuCacheMode, hazardTrackingMode, type;
- (instancetype)initWithDevice:(IOSwineMetalDevice *)device descriptor:(MTLHeapDescriptor *)desc;
- (void)releaseRange:(IWHeapRange *)range;
@end
@interface IOSwineMetalBuffer : _MTLObjectWithLabel {
    bool _external;
    IWDeallocator _deallocator;
  @package
    IOSwineMetalHeap *_heap;
    IWHeapRange _range;
}
@property(readonly) IOSwineMetalDevice *device;
@property(readonly) NSUInteger length, resourceOptions;
@property(readonly) void *contents;
- (instancetype)initWithDevice:(IOSwineMetalDevice *)device length:(NSUInteger)n options:(NSUInteger)options;
- (instancetype)initWithDevice:(IOSwineMetalDevice *)device bytesNoCopy:(void *)pointer length:(NSUInteger)n
                       options:(NSUInteger)options deallocator:(IWDeallocator)deallocator;
- (IOSwineMetalTexture *)newTextureWithDescriptor:(MTLTextureDescriptor *)desc offset:(NSUInteger)offset
                                      bytesPerRow:(NSUInteger)bytesPerRow;
@end

@interface IOSwineMetalTexture : _MTLObjectWithLabel {
    uint8_t *_pixels;
    size_t _bpp, _stride, _storageBytes;
    bool _external;
    IWDeallocator _deallocator;
    IOSwineMetalBuffer *_buffer;
    NSUInteger _bufferOffset, _bufferBytesPerRow;
    IOSwineMetalTexture *_parentTexture;
    NSUInteger _cpuCacheMode, _hazardTrackingMode, _resourceOptions;
    IWTextureSwizzle _swizzle;
    IOSwineMetalRemoteObject *_sample;
    IOSwineMetalRemoteObject *_deferred;
    IOSwineMetalRemoteObject *_resident;
    bool _gpuDirty, _cpuDirty;
    uint32_t _residentSeed, _residentUsage;
    uint32_t _deferredSeed;
    uint32_t _sampleSeed;
  @package
    IOSwineMetalHeap *_heap;
    IWHeapRange _range;
  @public
    NSUInteger _textureType, _sampleCount, _mipLevels, _arrayLength, _depth;
}
@property(readonly) IOSwineMetalDevice *device;
@property(readonly) IOSurfaceRef iosurface;
@property(readonly) NSUInteger width, height, usage, storageMode, pixelFormat;
@property(readonly, getter=isFramebufferOnly) bool framebufferOnly;
- (NSUInteger)depth;
- (NSUInteger)residentLayerCount;
- (instancetype)initWithDevice:(IOSwineMetalDevice *)device descriptor:(MTLTextureDescriptor *)desc
                       surface:(IOSurfaceRef)surface;
- (instancetype)initWithBuffer:(IOSwineMetalBuffer *)buffer descriptor:(MTLTextureDescriptor *)desc
                        offset:(NSUInteger)offset bytesPerRow:(NSUInteger)bytesPerRow;
- (instancetype)initWithDevice:(IOSwineMetalDevice *)device bytesNoCopy:(void *)pointer length:(NSUInteger)length
                    descriptor:(MTLTextureDescriptor *)desc deallocator:(IWDeallocator)deallocator;
- (instancetype)initWithParent:(IOSwineMetalTexture *)parent pixelFormat:(NSUInteger)pixelFormat
                   textureType:(NSUInteger)textureType levels:(IWRange)levels slices:(IWRange)slices
                       swizzle:(IWTextureSwizzle)swizzle;
- (id)rootResource;
- (IOSwineMetalTexture *)residentRoot;
- (bool)hasResident;
- (bool)isGpuDirty;
- (uint32_t)ensureResidentWithLoad:(bool)needContents retaining:(NSMutableArray *)keep;
- (bool)uploadResidentLevel:(uint32_t)level slice:(uint32_t)slice x:(uint32_t)x y:(uint32_t)y
                      width:(uint32_t)w height:(uint32_t)h bytes:(const uint8_t *)src stride:(size_t)stride;
- (bool)downloadResidentLevel:(uint32_t)level slice:(uint32_t)slice x:(uint32_t)x y:(uint32_t)y
                        width:(uint32_t)w height:(uint32_t)h into:(uint8_t *)dst stride:(size_t)stride;
- (bool)syncResidentToCPU;
- (void)markResidentWritten;
- (void)invalidateSample;
- (bool)withLockedImage:(bool (^)(IWImage))operation readOnly:(bool)readOnly;
- (IOSwineMetalRemoteObject *)sampleSnapshot;
- (bool)scanoutPass:(IWPass)pass draws:(const IWBytes *)draws;
@end

@implementation IOSwineMetalDevice
- (instancetype)initWithAcceleratorPort:(uint32_t)port {
    if (!(self = [super init])) return nil;
    _client.fd = -1;
    if (!adopt([IOSwineMetalDevice class], "MTLDeviceSPI") || !adopt([IOSwineMetalDevice class], "MTLDevice") ||
        !port || IORegistryEntryGetRegistryEntryID(port, &_registryID) || !_registryID || IOObjectRetain(port))
        return nil;
    _service = port;
    const char *socket = getenv("IOSWINE_METAL_HELPER_SOCK");
    const char *scanout = getenv("IOSWINE_METAL_SCANOUT");
    _scanoutEnabled = scanout && !strcmp(scanout,"1");
    if (socket) {
        IWBytes identity = {0};
        bool ok =
            iw_connect(&_client, socket) && iw_rpc(&_client, IW_HELLO, NULL, 0, &identity) && identity.size;
        if (ok) {
            _identity = [NSString stringWithUTF8String:(const char *)identity.data];
            _vertexInput = iw087_hello_has_token((const char *)identity.data, identity.size, IW_VERTEX_INPUT_TOKEN);
            _mrt = iw087_hello_has_token((const char *)identity.data, identity.size, IW_MRT_TOKEN);
            if (iw087_hello_has_token((const char *)identity.data, identity.size, IW087_TOKEN)) {
                IWBytes caps = {0};
                if (iw_rpc_op(&_client, IW087_CAPS, NULL, 0, &caps) &&
                    iw087_parse_caps(caps.data, caps.size, &_caps) && (_caps.flags & IW087_CAP_RESIDENT))
                    _caps087 = true;
                iw_free(&caps);
            }
        }
        iw_free(&identity);
        if (!_identity)
            return nil;
    }
    iw_install_drawable_hooks();
    return self;
}
- (const char *)lastClientError {
    return _client.error[0] ? _client.error : NULL;
}
- (void)dealloc {
    if (_identity || _service)
        iw_close(&_client);
    if (_service)
        IOObjectRelease(_service);
}
- (uint32_t)acceleratorPort { return _service; }
- (uint64_t)registryID { return _registryID; }
- (NSString *)name {
    return _identity ?: @"IOSwineMetal";
}
- (bool)remote {
    return _identity != nil;
}
- (bool)hasExtended087 {
    return _caps087;
}
- (bool)hasMultipleRenderTargets {
    return _caps087 && _mrt;
}
- (uint32_t)requestWordOp:(uint32_t)op bytes:(const void *)p length:(size_t)n error:(NSError **)error {
    @synchronized(self) {
        IWBytes reply = {0};
        uint32_t value = 0;
        if (iw_rpc_op(&_client, op, p, n, &reply) && reply.size == 4)
            __builtin_memcpy(&value, reply.data, 4);
        if (!value && error)
            *error = pluginError(1, [NSString stringWithUTF8String:_client.error] ?: @"Invalid helper reply");
        iw_free(&reply);
        return value;
    }
}
- (uint32_t)requestWord:(enum IWOpcode)op bytes:(const void *)p length:(size_t)n error:(NSError **)error {
    return [self requestWordOp:(uint32_t)op bytes:p length:n error:error];
}
- (bool)emptyReplyOp:(uint32_t)op bytes:(const void *)p length:(size_t)n {
    @synchronized(self) {
        IWBytes reply = {0};
        bool ok = iw_rpc_op(&_client, op, p, n, &reply) && !reply.size;
        iw_free(&reply);
        return ok;
    }
}
- (bool)emptyReply:(enum IWOpcode)op bytes:(const void *)p length:(size_t)n {
    return [self emptyReplyOp:(uint32_t)op bytes:p length:n];
}
- (bool)requestBytesOp:(uint32_t)op bytes:(const void *)p length:(size_t)n reply:(IWBytes *)reply {
    @synchronized(self) {
        return iw_rpc_op(&_client, op, p, n, reply);
    }
}
- (void)releaseHandle:(uint32_t)handle {
    if (handle)
        [self emptyReply:IW_RELEASE bytes:&handle length:4];
}
- (bool)sync {
    @synchronized(self) {
        return iw_wait_queue(&_client) == IWCompleted;
    }
}
- (bool)configureScanoutWidth:(uint32_t)width height:(uint32_t)height {
    if (!_scanoutEnabled) return false;
    @synchronized(self) {
        if (_scanoutConfigured && _scanoutWidth == width && _scanoutHeight == height) return true;
        uint32_t config[] = {width, height, BGRA8Unorm};
        uint32_t caps = [self requestWord:IW_SCANOUT_CONFIG bytes:config length:sizeof(config) error:NULL];
        _scanoutConfigured = (caps & IW_AHARDWAREBUFFER) != 0;
        _scanoutWidth = width; _scanoutHeight = height;
        return _scanoutConfigured;
    }
}
- (bool)configureScanout:(IWPass)pass {
    return [self configureScanoutWidth:pass.width height:pass.height];
}
- (void)endScanout {
    if (!_scanoutEnabled) return;
    @synchronized(self) {
        if (_scanoutConfigured) [self emptyReply:IW_SCANOUT_DRAIN bytes:NULL length:0];
        _scanoutConfigured = false;
    }
}
- (bool)scanout:(IWPass)pass draws:(const IWBytes *)draws readback:(const IWImage *)image deferred:(uint32_t *)handle {
    @synchronized(self) {
        bool ok = iw_scanout_pass(&_client,pass,draws,image,handle);
        if (!ok) _scanoutConfigured = false;
        return ok;
    }
}
- (bool)readSnapshot:(uint32_t)handle into:(IWImage)image {
    @synchronized(self) {
        IWBytes reply = {0};
        bool ok = iw_image_valid(image) && iw_rpc(&_client,IW_SCANOUT_READ,&handle,sizeof(handle),&reply) &&
                  reply.size == image.width*image.height*4;
        if (ok) for (size_t y=0; y<image.height; ++y)
            __builtin_memcpy(image.bytes+y*image.stride,reply.data+y*image.width*4,image.width*4);
        iw_free(&reply);
        return ok;
    }
}
- (bool)render:(IWPass)pass draws:(const IWBytes *)draws image:(IWImage)image extended:(bool)extended {
    @synchronized(self) {
        return iw_render_pass(&_client, image, pass, draws, extended);
    }
}
- (id)_deviceWrapper { return self; }

- (void)initLimits {
    IWDeviceLimits *limits = (IWDeviceLimits *)[super limits];
    limits->maxFramebufferStorageBits = 32;
    limits->maxColorAttachments = 1;
    limits->maxTextureWidth2D = limits->maxTextureHeight2D = MaxTextureDimension;
    limits->maxTextureLayers = 2048;
    limits->iosurfaceTextureAlignmentBytes = limits->iosurfaceReadOnlyTextureAlignmentBytes = 4;
    limits->maxBufferLength = MaxBufferLength;
}
/* 23G90 maps profile 2 to an empty GPU family vector. Keep the framework's
 * real feature-query allocation/validation, and report Apple1..Apple4 plus
 * Common1..Common2 from supportsFamily: while keeping Apple6 (1006, residency
 * sets) and Metal3/Metal4 (5001/5002) false. */
- (uint64_t)featureProfile { return 2; }
- (void)initFeatureQueries { [super initFeatureQueries]; }
- (void)initWorkarounds { [super initWorkarounds]; }
- (bool)supportsFamily:(long long)family {
    return (family >= 1001 && family <= 1004) || (family >= 3001 && family <= 3002);
}
- (bool)supportsFeatureSet:(NSUInteger)set { return set <= 17; }
- (bool)supportsTextureSampleCount:(NSUInteger)count {
    if (count == 1) return true;
    if (count == 4 && self.remote) {
        if (_caps087)
            return (iw087_caps_usage(&_caps, BGRA8Unorm, 4) & IW087_USAGE_COLOR) != 0 ||
                   (iw087_caps_usage(&_caps, IW_RGBA8Unorm, 4) & IW087_USAGE_COLOR) != 0;
        return true;
    }
    return false;
}
- (bool)hasUnifiedMemory { return true; }
- (NSUInteger)maxBufferLength { return MaxBufferLength; }
- (NSUInteger)recommendedMaxWorkingSetSize { return MaxBufferLength; }
- (NSUInteger)sharedMemorySize { return MaxBufferLength; }
- (NSUInteger)dedicatedMemorySize { return 0; }
- (NSUInteger)currentAllocatedSize { return 0; }
/* AGXG17FamilyDevice on 23G90 forwards this query with the original format. */
- (NSUInteger)minimumTextureBufferAlignmentForPixelFormat:(NSUInteger)format {
    return [self minimumLinearTextureAlignmentForPixelFormat:format];
}
- (IWSizeAndAlign)heapTextureSizeAndAlignWithDescriptor:(MTLTextureDescriptor *)desc {
    if (!desc) return (IWSizeAndAlign){0, 0};
    size_t bpp = iw_pixel_format_bpp(desc.pixelFormat) ?: iw087_texel_bytes(desc.pixelFormat);
    NSUInteger w = desc.width, h = desc.height, d = desc.depth ?: 1;
    if (!bpp || !w || !h || !d || w > MaxTextureDimension || h > MaxTextureDimension || d > 2048 ||
        w > SIZE_MAX / bpp || h > SIZE_MAX / (w * bpp))
        return (IWSizeAndAlign){0, 0};
    NSUInteger total = 0, levels = desc.mipmapLevelCount, layers = desc.arrayLength, samples = desc.sampleCount;
    NSUInteger faces = (desc.textureType == TextureCube || desc.textureType == TextureCubeArray) ? 6 : 1;
    if (!levels || levels > 15 || !layers || !samples || layers > MaxBufferLength / faces)
        return (IWSizeAndAlign){0, 0};
    NSUInteger totalLayers = layers * faces;
    for (NSUInteger i = 0; i < levels; ++i) {
        NSUInteger sliceBytes = w * h * bpp;
        if (sliceBytes > MaxBufferLength / d) return (IWSizeAndAlign){0, 0};
        NSUInteger bytes = sliceBytes * d;
        if (bytes > MaxBufferLength - total) return (IWSizeAndAlign){0, 0};
        total += bytes;
        w = w > 1 ? w / 2 : 1;
        h = h > 1 ? h / 2 : 1;
        d = d > 1 ? d / 2 : 1;
    }
    if (total > MaxBufferLength / totalLayers || total * totalLayers > MaxBufferLength / samples)
        return (IWSizeAndAlign){0, 0};
    return (IWSizeAndAlign){total * totalLayers * samples, 64};
}
- (IWSizeAndAlign)heapBufferSizeAndAlignWithLength:(NSUInteger)length options:(NSUInteger)options {
    (void)options;
    if (!length || length > MaxBufferLength) return (IWSizeAndAlign){0, 0};
    return (IWSizeAndAlign){length, 64};
}
- (id)newHeapWithDescriptor:(MTLHeapDescriptor *)desc {
    return [[IOSwineMetalHeap alloc] initWithDevice:self descriptor:desc];
}
- (id)newDepthStencilStateWithDescriptor:(MTLDepthStencilDescriptor *)desc {
    return desc ? [[IOSwineMetalDepthStencilState alloc] initWithDevice:self descriptor:desc] : nil;
}
- (id)newFence { return [[IOSwineMetalFence alloc] initWithDevice:self]; }
- (id)newEvent { return [[IOSwineMetalEvent alloc] initWithDevice:self]; }
- (id)newSharedEvent { return [[IOSwineMetalEvent alloc] initWithDevice:self]; }
- (bool)supports087 { return _caps087; }
- (id)newVisibleFunctionTableWithDescriptor:(id)desc { (void)desc; return nil; }
- (id)newIntersectionFunctionTableWithDescriptor:(id)desc { (void)desc; return nil; }
- (IOSwineMetalCommandQueue *)newCommandQueueWithDescriptor:(id)descriptor {
    if (!descriptor) return nil;
    return [[IOSwineMetalCommandQueue alloc] initWithDevice:self];
}
/* -newCommandQueue is inherited: it builds and dispatches the descriptor. */
- (IOSwineMetalTexture *)newTextureWithDescriptor:(MTLTextureDescriptor *)desc
                                        iosurface:(IOSurfaceRef)surface plane:(NSUInteger)plane {
    iw_install_drawable_hooks();
    return !surface || plane ? nil : [[IOSwineMetalTexture alloc] initWithDevice:self descriptor:desc surface:surface];
}
- (IOSwineMetalTexture *)newTextureWithDescriptor:(MTLTextureDescriptor *)desc {
    return [[IOSwineMetalTexture alloc] initWithDevice:self descriptor:desc surface:NULL];
}
- (IOSwineMetalTexture *)newTextureWithBytesNoCopy:(void *)pointer length:(NSUInteger)length
                                        descriptor:(MTLTextureDescriptor *)desc
                                       deallocator:(IWDeallocator)deallocator {
    return [[IOSwineMetalTexture alloc] initWithDevice:self bytesNoCopy:pointer length:length
                                            descriptor:desc deallocator:deallocator];
}
- (IOSwineMetalSampler *)newSamplerStateWithDescriptor:(MTLSamplerDescriptor *)desc {
    if (!self.remote || !desc || !desc.normalizedCoordinates || desc.maxAnisotropy != 1 ||
        desc.compareFunction > 7 || (!_caps087 && desc.compareFunction != 0))
        return nil;
    if (!_caps087) {
        if (desc.mipFilter) return nil;
        IWSampler sampler = {desc.minFilter, desc.magFilter, desc.sAddressMode, desc.tAddressMode};
        uint32_t h = [self requestWord:IW_SAMPLER bytes:&sampler length:sizeof(sampler) error:NULL];
        return h ? [[IOSwineMetalSampler alloc] initWithDevice:self handle:h] : nil;
    }
    if (desc.mipFilter > 2) return nil;
    float lodMin = [desc respondsToSelector:@selector(lodMinClamp)] ? desc.lodMinClamp : 0.0f;
    float lodMax = [desc respondsToSelector:@selector(lodMaxClamp)] ? desc.lodMaxClamp : 3.40282347e+38f;
    if (lodMax > 3.40282347e+38f) lodMax = 3.40282347e+38f;
    uint32_t h = 0;
    if (desc.mipFilter != 0 || lodMin != 0.0f) {
        IWBytes req = {0};
        if (iw087_append_sampler_req(&req.data, &req.size, &req.capacity, (uint32_t)desc.minFilter,
                                     (uint32_t)desc.magFilter, (uint32_t)desc.sAddressMode,
                                     (uint32_t)desc.tAddressMode, (uint32_t)desc.mipFilter, lodMin, lodMax))
            h = [self requestWordOp:IW087_SAMPLER bytes:req.data length:req.size error:NULL];
        iw_free(&req);
    } else {
        IWSampler sampler = {desc.minFilter, desc.magFilter, desc.sAddressMode, desc.tAddressMode};
        h = [self requestWord:IW_SAMPLER bytes:&sampler length:sizeof(sampler) error:NULL];
    }
    return h ? [[IOSwineMetalSampler alloc] initWithDevice:self handle:h] : nil;
}
static bool validBufferOptions(NSUInteger options, bool allowPrivate) {
    NSUInteger storage = (options >> 4) & 0xf;
    if (options & ~0x3f1ul) return false;
    if ((options & 0xf) > 1) return false;
    if ((options & 0x300) == 0x300) return false;
    return storage == 0 || (allowPrivate && storage == 2);
}
- (IOSwineMetalBuffer *)newBufferWithLength:(NSUInteger)n options:(NSUInteger)options {
    /* Shared/private storage, default/write-combined CPU cache, Metal hazard tracking modes 0..2. */
    if (!n || n > MaxBufferLength || !validBufferOptions(options, true)) return nil;
    return [[IOSwineMetalBuffer alloc] initWithDevice:self length:n options:options];
}
- (IOSwineMetalBuffer *)newBufferWithBytes:(const void *)p length:(NSUInteger)n options:(NSUInteger)options {
    if (!p || !validBufferOptions(options, false))
        return nil;
    IOSwineMetalBuffer *buffer = [self newBufferWithLength:n options:options];
    if (buffer)
        __builtin_memcpy(buffer.contents, p, n);
    return buffer;
}
- (IOSwineMetalBuffer *)newBufferWithBytesNoCopy:(void *)pointer length:(NSUInteger)n
                                         options:(NSUInteger)options deallocator:(IWDeallocator)deallocator {
    if (!pointer || !n || n > MaxBufferLength || !validBufferOptions(options, false))
        return nil;
    return [[IOSwineMetalBuffer alloc] initWithDevice:self bytesNoCopy:pointer length:n
                                              options:options deallocator:deallocator];
}
- (id)newLibrary:(enum IWOpcode)op bytes:(const void *)p length:(size_t)n error:(NSError **)error {
    uint32_t handle = [self requestWord:op bytes:p length:n error:error];
    if (!handle) return nil;
    return [[IOSwineMetalLibrary alloc] initWithDevice:self handle:handle
                                              airBytes:(op == IW_AIR ? p : NULL)
                                                length:(op == IW_AIR ? n : 0)];
}
- (id)newLibraryWithData:(id)data error:(NSError **)error {
    const void *p = NULL;
    size_t n = 0;
    __attribute__((objc_precise_lifetime)) id mapped = data ? dispatch_data_create_map(data, &p, &n) : nil;
    if (!mapped || !n || !self.remote) {
        if (error)
            *error = pluginError(1, @"Expected metallib dispatch_data and a Vulkan helper.");
        return nil;
    }
    return [self newLibrary:IW_AIR bytes:p length:n error:error];
}
- (id)newLibraryWithFile:(NSString *)filepath error:(NSError **)error {
    if (!filepath || !self.remote) {
        if (error)
            *error = pluginError(1, @"Expected metallib path and a Vulkan helper.");
        return nil;
    }
    NSData *data = [NSData dataWithContentsOfFile:filepath options:0 error:error];
    if (!data || !data.length) {
        if (error && !*error)
            *error = pluginError(1, @"Failed to read metallib file.");
        return nil;
    }
    return [self newLibrary:IW_AIR bytes:data.bytes length:data.length error:error];
}
- (id)newLibraryWithURL:(NSURL *)url error:(NSError **)error {
    NSString *path = url ? url.path : nil;
    return [self newLibraryWithFile:path error:error];
}
- (id)newDefaultLibraryWithBundle:(NSBundle *)bundle error:(NSError **)error {
    NSString *path = bundle ? [bundle pathForResource:@"default" ofType:@"metallib"] : nil;
    if (!path) {
        if (error)
            *error = pluginError(1, @"Bundle has no default.metallib resource.");
        return nil;
    }
    return [self newLibraryWithFile:path error:error];
}
- (id)newDefaultLibrary {
    return [self newDefaultLibraryWithBundle:[NSBundle mainBundle] error:NULL];
}
/* Field-based MTLCompileOptions validation (Skiko sets fastMathEnabled and
 * languageVersion). Preprocessor macros become a #define prologue; the helper
 * compiles precisely, which is a legal implementation of fast math too. */
static NSString *compileOptionsPrologue(MTLCompileOptions *o, IWBytes *prologue) {
    if (!o) return nil;
    NSUInteger version = [o respondsToSelector:@selector(languageVersion)] ? o.languageVersion : 0;
    if (version && ((version >> 16) < 1 || (version >> 16) > 3 || (version & 0xffff) > 9))
        return @"Unsupported MTLCompileOptions.languageVersion.";
    if ([o respondsToSelector:@selector(libraries)] && o.libraries.count)
        return @"MTLCompileOptions.libraries (dynamic libraries) are unsupported.";
    if ([o respondsToSelector:@selector(libraryType)] && o.libraryType)
        return @"MTLCompileOptions.libraryType dynamic is unsupported.";
    if ([o respondsToSelector:@selector(installName)] && o.installName)
        return @"MTLCompileOptions.installName is unsupported.";
    NSDictionary *macros = [o respondsToSelector:@selector(preprocessorMacros)] ? o.preprocessorMacros : nil;
    NSArray *keys = macros.count ? macros.allKeys : nil;
    for (NSUInteger i = 0; i < keys.count; ++i) {
        id key = keys[i], value = [macros objectForKey:key];
        if (![key isKindOfClass:[NSString class]]) return @"MTLCompileOptions.preprocessorMacros key is not a string.";
        const char *k = [(NSString *)key UTF8String], *v = [[value description] UTF8String];
        if (!k || !*k || !v) return @"Invalid MTLCompileOptions.preprocessorMacros entry.";
        for (const char *c = k; *c; ++c)
            if (!((*c >= 'A' && *c <= 'Z') || (*c >= 'a' && *c <= 'z') || (*c >= '0' && *c <= '9') || *c == '_'))
                return @"Invalid MTLCompileOptions.preprocessorMacros name.";
        for (const char *c = v; *c; ++c)
            if (*c == '\n' || *c == '\r') return @"Multi-line MTLCompileOptions.preprocessorMacros value.";
        if (!iw_append(prologue, "#define ", 8) || !iw_append(prologue, k, strlen(k)) ||
            !iw_append(prologue, " ", 1) || !iw_append(prologue, v, strlen(v)) || !iw_append(prologue, "\n", 1))
            return @"Out of memory for MSL preprocessor macros.";
    }
    if (prologue->size && !iw_append(prologue, "#line 1\n", 8)) return @"Out of memory for MSL preprocessor macros.";
    return nil;
}
- (id)newLibraryWithSource:(NSString *)source options:(id)options error:(NSError **)error {
    if (!self.remote || !source || (options && ![options isKindOfClass:[MTLCompileOptions class]])) {
        if (error)
            *error = pluginError(1, options && self.remote && source ? @"Compile options are not MTLCompileOptions."
                                                                     : @"MSL compilation requires the Vulkan helper.");
        return nil;
    }
    IWBytes prologue = {0};
    NSString *why = compileOptionsPrologue(options, &prologue);
    if (why) {
        iw_free(&prologue);
        if (error) *error = pluginError(1, why);
        return nil;
    }
    const char *p = source.UTF8String;
    size_t n = [source lengthOfBytesUsingEncoding:4];
    if (prologue.size) {
        id lib = nil;
        if (p && iw_append(&prologue, p, n))
            lib = [self newLibrary:IW_MSL bytes:prologue.data length:prologue.size error:error];
        else if (error)
            *error = pluginError(1, @"Out of memory for MSL source.");
        iw_free(&prologue);
        return lib;
    }
    const char *mode = getenv("IOSWINE_METAL_COMPILER");
    /* The pinned Apple frontend can abort the calling app before returning
     * a diagnostic. Run it only for an explicit compiler comparison. */
    if (!mode || strcmp(mode, "apple"))
        return [self newLibrary:IW_MSL bytes:p length:n error:error];

    IWBytes air = {0}, diagnostic = {0};
    id lib = nil;
    if (p && iw_compile_apple(p, n, &air, &diagnostic)) {
        lib = [self newLibrary:IW_AIR bytes:air.data length:air.size error:error];
    } else if (error) {
        NSString *why = nil;
        if (diagnostic.size && !diagnostic.data[diagnostic.size - 1])
            why = [NSString stringWithUTF8String:(const char *)diagnostic.data];
        *error = pluginError(1, why ?: @"MTLCompiler returned no AIR metallib.");
    }
    iw_free(&air);
    iw_free(&diagnostic);
    return lib;
}
- (void)newLibraryWithSource:(NSString *)source options:(id)options
           completionHandler:(IWFunctionCompletionHandler)completionHandler {
    NSError *err = nil;
    id lib = [self newLibraryWithSource:source options:options error:&err];
    if (completionHandler) completionHandler(lib, lib ? nil : (err ?: pluginError(1, @"MSL compilation failed.")));
}
- (id)newComputePipelineStateWithFunction:(IOSwineMetalFunction *)fn options:(NSUInteger)options reflection:(id *)reflection error:(NSError **)error {
    if (reflection) *reflection = nil;
    if (!(_caps.flags & IW087_CAP_COMPUTE) || options || ![fn isKindOfClass:[IOSwineMetalFunction class]] ||
        fn.library.device != self || fn.functionType != 3) {
        if (error) *error = pluginError(2, @"Expected a compute function on this device and no reflection options.");
        return nil;
    }
    IWBytes req = {0}, reply = {0};
    size_t n = [fn.name lengthOfBytesUsingEncoding:4];
    uint32_t result[8];
    bool ok = iw087_append_kernel_req(&req.data,&req.size,&req.capacity,fn.library.handle,fn.name.UTF8String,n);
    @synchronized(self) {
        ok = ok && [self requestBytesOp:IW087_COMPUTE_PIPELINE bytes:req.data length:req.size reply:&reply] && reply.size == sizeof(result);
        if (!ok && error) *error = pluginError(2, [NSString stringWithUTF8String:_client.error] ?: @"Compute compilation failed.");
    }
    if (ok) __builtin_memcpy(result, reply.data, sizeof(result));
    iw_free(&req); iw_free(&reply);
    if (!ok || !result[0]) return nil;
    IOSwineMetalComputePipelineState *p = [[IOSwineMetalComputePipelineState alloc] initWithDevice:self handle:result[0]];
    if (!p) { [self releaseHandle:result[0]]; return nil; }
    __builtin_memcpy(p->_writableTextures,result+4,sizeof(p->_writableTextures));
    p.maxTotalThreadsPerThreadgroup = result[1]; p.threadExecutionWidth = result[2]; p.staticThreadgroupMemoryLength = result[3];
    return p;
}
- (id)newComputePipelineStateWithFunction:(IOSwineMetalFunction *)fn error:(NSError **)error {
    return [self newComputePipelineStateWithFunction:fn options:0 reflection:NULL error:error];
}
- (id)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)desc options:(NSUInteger)options reflection:(id *)reflection error:(NSError **)error {
    if (desc.stageInputDescriptor || desc.supportIndirectCommandBuffers) {
        if (error) *error = pluginError(2, @"Compute stage input descriptors and indirect command buffers are unsupported.");
        if (reflection) *reflection = nil;
        return nil;
    }
    IOSwineMetalComputePipelineState *p = [self newComputePipelineStateWithFunction:desc.computeFunction options:options reflection:reflection error:error];
    if (desc.maxTotalThreadsPerThreadgroup && desc.maxTotalThreadsPerThreadgroup < p.maxTotalThreadsPerThreadgroup)
        p.maxTotalThreadsPerThreadgroup = desc.maxTotalThreadsPerThreadgroup;
    p.label = desc.label;
    return p;
}
- (void)newComputePipelineStateWithFunction:(IOSwineMetalFunction *)fn completionHandler:(IWPipelineCompletionHandler)handler {
    NSError *error = nil;
    id p = [self newComputePipelineStateWithFunction:fn error:&error];
    if (handler) handler(p,error);
}
- (void)newComputePipelineStateWithFunction:(IOSwineMetalFunction *)fn options:(NSUInteger)options completionHandler:(IWPipelineReflectionCompletionHandler)handler {
    NSError *error = nil; id reflection = nil;
    id p = [self newComputePipelineStateWithFunction:fn options:options reflection:&reflection error:&error];
    if (handler) handler(p,reflection,error);
}
- (void)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)desc options:(NSUInteger)options completionHandler:(IWPipelineReflectionCompletionHandler)handler {
    NSError *error = nil; id reflection = nil;
    id p = [self newComputePipelineStateWithDescriptor:desc options:options reflection:&reflection error:&error];
    if (handler) handler(p,reflection,error);
}
- (id)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)desc error:(NSError **)error {
    IOSwineMetalFunction *v = desc.vertexFunction, *f = desc.fragmentFunction;
    MTLRenderPipelineColorAttachmentDescriptor *c = desc.colorAttachments[0];
    NSUInteger colorFormat = c.pixelFormat, depthFormat = desc.depthAttachmentPixelFormat;
    NSUInteger stencilFormat = desc.stencilAttachmentPixelFormat, samples = desc.rasterSampleCount;
    bool ok = self.remote && [v isKindOfClass:[IOSwineMetalFunction class]] &&
              [f isKindOfClass:[IOSwineMetalFunction class]] && v.library.device == self &&
              f.library.device == self && (samples == 1 || samples == 4) && desc.rasterizationEnabled &&
              !desc.alphaToCoverageEnabled && !desc.alphaToOneEnabled && !desc.supportIndirectCommandBuffers &&
              (!depthFormat || iw087_depth_format(depthFormat)) &&
              (!stencilFormat || iw087_stencil_format(stencilFormat)) &&
              (!depthFormat || !stencilFormat || depthFormat == stencilFormat ||
               (!_caps087 && depthFormat == IW_Depth32Float));
    uint32_t extraColors[IW087_MAX_COLORS] = {0}, colorCount = 1;
    for (NSUInteger i = 1; i < IW087_MAX_COLORS; ++i) {
        NSUInteger format = desc.colorAttachments[i].pixelFormat;
        if (!format) continue;
        extraColors[i] = (uint32_t)format;
        colorCount = (uint32_t)i + 1;
    }
    if (!ok) {
        if (error)
            *error = pluginError(2, @"Unsupported pipeline state or shader device.");
        return nil;
    }
    if (colorCount > 1) {
        bool formats = true;
        for (uint32_t i = 1; i < colorCount; ++i)
            formats = formats && (!extraColors[i] || iw087_color_format(extraColors[i]));
        if (!_caps087 || !_mrt || !formats) {
            static const char *const k[] = {"count", "mrt", "fmt1", "fmt2", "fmt3"};
            const uint64_t v[] = {colorCount, _caps087 && _mrt, extraColors[1], extraColors[2], extraColors[3]};
            iw_log_kv("pipeline-mrt-reject", k, v, 5);
            if (error)
                *error = pluginError(2, !formats ? @"Unsupported extra color attachment pixel format."
                                                 : @"Multiple color attachments require a metal-mrt-v1 helper.");
            return nil;
        }
    }
    if (!iw087_color_format(colorFormat)) {
        if (error) *error = pluginError(2, @"Unsupported color attachment pixel format.");
        return nil;
    }
    /* The legacy helper renders BGRA8 only; RGBA8 targets are rendered as BGRA8 and
     * swizzled by the guest. R8/RG8/RGBA16F need the 087 resident-image helper. */
    if (!_caps087 && colorFormat != BGRA8Unorm && colorFormat != IW_RGBA8Unorm) {
        if (error)
            *error = pluginError(2, @"R8/RG8/RGBA16Float render targets require a metal-087-v1 helper.");
        return nil;
    }
    NSUInteger vn = [v.name lengthOfBytesUsingEncoding:4], fn = [f.name lengthOfBytesUsingEncoding:4];
    IWBlend blend = {c.blendingEnabled ? 1u : 0u, (uint32_t)c.sourceRGBBlendFactor,
                     (uint32_t)c.destinationRGBBlendFactor, (uint32_t)c.rgbBlendOperation,
                     (uint32_t)c.sourceAlphaBlendFactor, (uint32_t)c.destinationAlphaBlendFactor,
                     (uint32_t)c.alphaBlendOperation, (uint32_t)c.writeMask};
    MTLVertexDescriptor *vertex = desc.vertexDescriptor;
    if (vertex && !(_caps087 && _vertexInput)) {
        if (error) *error = pluginError(2, @"Vertex descriptors require a vertex-input-v1 helper.");
        return nil;
    }
    uint32_t streams = 0;
    bool only087 = _caps087 && (vertex || colorFormat != BGRA8Unorm || depthFormat != 0 || stencilFormat != 0 ||
                                samples != 1 || colorCount > 1);
    IWBytes req = {0};
    uint32_t legacyHandle = 0, handle087 = 0;
    if (only087) {
        uint32_t blendWords[8] = {blend.enabled, blend.srcRGB, blend.dstRGB, blend.opRGB,
                                  blend.srcAlpha, blend.dstAlpha, blend.opAlpha, blend.writeMask};
        if (colorCount > 1) {
            uint32_t formats[IW087_MAX_COLORS] = {(uint32_t)colorFormat}, blends[IW087_MAX_COLORS][8] = {{0}};
            __builtin_memcpy(blends[0], blendWords, sizeof(blendWords));
            for (uint32_t i = 1; i < colorCount; ++i) {
                MTLRenderPipelineColorAttachmentDescriptor *x = desc.colorAttachments[i];
                formats[i] = extraColors[i];
                if (!formats[i]) continue;
                uint32_t w[8] = {x.blendingEnabled ? 1u : 0u, (uint32_t)x.sourceRGBBlendFactor,
                                 (uint32_t)x.destinationRGBBlendFactor, (uint32_t)x.rgbBlendOperation,
                                 (uint32_t)x.sourceAlphaBlendFactor, (uint32_t)x.destinationAlphaBlendFactor,
                                 (uint32_t)x.alphaBlendOperation, (uint32_t)x.writeMask};
                __builtin_memcpy(blends[i], w, sizeof(w));
            }
            ok = iw087_append_mrt_pipeline_req(&req.data, &req.size, &req.capacity, colorCount, formats, blends,
                                               (uint32_t)depthFormat, (uint32_t)stencilFormat, (uint32_t)samples,
                                               v.library.handle, f.library.handle, v.name.UTF8String, vn,
                                               f.name.UTF8String, fn);
        } else {
            ok = iw087_append_pipeline_req(&req.data, &req.size, &req.capacity, (uint32_t)colorFormat,
                                           (uint32_t)depthFormat, (uint32_t)stencilFormat, (uint32_t)samples,
                                           blendWords, v.library.handle, f.library.handle, v.name.UTF8String,
                                           vn, f.name.UTF8String, fn);
        }
        if (ok && vertex) {
            // Optional 0x8702 trailer: one seven-word record per active Metal attribute.
            uint32_t attrs[IW_SLOTS][7], count = 0;
            for (unsigned i = 0; i < IW_SLOTS; ++i) {
                MTLVertexAttributeDescriptor *a = vertex.attributes[i];
                if (!a.format) continue;
                if (a.bufferIndex >= IW_SLOTS || a.offset > UINT32_MAX || a.format > UINT32_MAX) {
                    ok = false;
                    break;
                }
                MTLVertexBufferLayoutDescriptor *l = vertex.layouts[a.bufferIndex];
                if (!l || l.stride > UINT32_MAX || l.stepFunction > 2 || l.stepRate > UINT32_MAX) {
                    ok = false;
                    break;
                }
                uint32_t record[] = {i, (uint32_t)a.format, (uint32_t)a.offset, (uint32_t)a.bufferIndex,
                                     (uint32_t)l.stride, (uint32_t)l.stepFunction, (uint32_t)l.stepRate};
                __builtin_memcpy(attrs[count++], record, sizeof(record));
                streams |= 1u << a.bufferIndex;
            }
            ok = ok && iw_append(&req, &count, sizeof(count)) && iw_append(&req, attrs, count * sizeof(*attrs));
            if (!ok && error) *error = pluginError(2, @"Invalid Metal vertex layout.");
        }
        handle087 = ok ? [self requestWordOp:colorCount > 1 ? IW087_PIPELINE_MRT : IW087_PIPELINE
                                       bytes:req.data
                                      length:req.size
                                       error:error]
                       : 0;
    } else {
        uint32_t head[] = {BGRA8Unorm, v.library.handle, f.library.handle, (uint32_t)vn};
        enum IWOpcode op = IW_PIPELINE;
        if (c.blendingEnabled || c.writeMask != 15) {
            ok = iw_append(&req, &blend, sizeof(blend));
            op = IW_PIPELINE2;
        }
        ok = ok && iw_append(&req, head, sizeof(head)) && iw_append(&req, v.name.UTF8String, vn) &&
             iw_append(&req, f.name.UTF8String, fn);
        legacyHandle = ok ? [self requestWord:op bytes:req.data length:req.size error:error] : 0;
    }
    iw_free(&req);
    if (!legacyHandle && !handle087) return nil;
    IOSwineMetalPipeline *pso = [[IOSwineMetalPipeline alloc] initWithDevice:self handle:legacyHandle];
    if (pso) {
        pso->_colorFormat = (uint32_t)colorFormat;
        pso->_depthFormat = (uint32_t)depthFormat;
        pso->_stencilFormat = (uint32_t)stencilFormat;
        pso->_sampleCount = (uint32_t)samples;
        pso->_handle087 = handle087;
        pso->_vertexStreams = streams;
        __builtin_memcpy(pso->_extraColors, extraColors, sizeof(extraColors));
        if (_caps087 && !handle087) {
            pso->_vLib = v.library;
            pso->_fLib = f.library;
            pso->_vName = [v.name copy];
            pso->_fName = [f.name copy];
            pso->_blend = blend;
        }
    } else if (handle087) {
        [self releaseHandle:handle087];
    }
    return pso;
}
/* 23G90 -[_MTLDevice newRenderPipelineStateWithDescriptor:*] forwards to
 * -[_MTLDevice compiler], which is nil on plugin devices and hangs async callers. */
- (id)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)desc options:(NSUInteger)options
                                reflection:(id *)reflection error:(NSError **)error {
    if (reflection) *reflection = nil;
    if (options) {
        if (error) *error = pluginError(2, @"Render pipeline reflection and binary archive options are unsupported.");
        return nil;
    }
    return [self newRenderPipelineStateWithDescriptor:desc error:error];
}
- (void)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)desc
                           completionHandler:(IWPipelineCompletionHandler)completionHandler {
    NSError *err = nil;
    id pso = [self newRenderPipelineStateWithDescriptor:desc error:&err];
    if (completionHandler)
        completionHandler(pso, pso ? nil : (err ?: pluginError(2, @"Unsupported pipeline state or shader device.")));
}
- (void)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)desc options:(NSUInteger)options
                           completionHandler:(IWPipelineReflectionCompletionHandler)completionHandler {
    id refl = nil;
    NSError *err = nil;
    id pso = [self newRenderPipelineStateWithDescriptor:desc options:options reflection:&refl error:&err];
    if (completionHandler)
        completionHandler(pso, refl, pso ? nil : (err ?: pluginError(2, @"Unsupported pipeline state or shader device.")));
}
@end

@implementation IOSwineMetalHeap
+ (void)initialize { adopt(self, "MTLHeap"); }
- (instancetype)initWithDevice:(IOSwineMetalDevice *)device descriptor:(MTLHeapDescriptor *)desc {
    if (!desc || !desc.size || desc.size > MaxBufferLength || desc.type > 1 ||
        (desc.storageMode != 0 && desc.storageMode != 2) || desc.cpuCacheMode > 1 ||
        desc.hazardTrackingMode > 2 || !(self = [super init])) return nil;
    _device = device;
    _size = desc.size;
    _type = desc.type;
    _storageMode = desc.storageMode;
    _cpuCacheMode = desc.cpuCacheMode;
    _hazardTrackingMode = desc.hazardTrackingMode;
    _purgeable = 2;
    return self;
}
- (NSUInteger)usedSize { @synchronized(self) { return _used; } }
- (NSUInteger)currentAllocatedSize { return self.usedSize; }
- (NSUInteger)maxAvailableSizeWithAlignment:(NSUInteger)alignment {
    @synchronized(self) { return iw_heap_available(_ranges, _size, alignment); }
}
- (NSUInteger)setPurgeableState:(NSUInteger)state {
    @synchronized(self) {
        NSUInteger old = _purgeable;
        if (state >= 2 && state <= 4) _purgeable = state;
        return old;
    }
}
- (void)releaseRange:(IWHeapRange *)range {
    @synchronized(self) { iw_heap_release(&_ranges, range); _used -= range->length; }
}
- (id)buffer:(NSUInteger)n options:(NSUInteger)options placed:(bool)placed offset:(NSUInteger)offset {
    if (placed != (_type == 1) || !validBufferOptions(options, true)) return nil;
    options = _cpuCacheMode | (_storageMode << 4) | (_hazardTrackingMode << 8);
    IWSizeAndAlign sa = [_device heapBufferSizeAndAlignWithLength:n options:options];
    @synchronized(self) {
        if (!sa.size || sa.size > _size - _used) return nil;
        IOSwineMetalBuffer *b = [_device newBufferWithLength:n options:options];
        if (!b || !iw_heap_reserve(&_ranges, _size, &b->_range, sa.size, sa.align, placed, offset)) return nil;
        b->_heap = self;
        _used += sa.size;
        return b;
    }
}
- (id)newBufferWithLength:(NSUInteger)n options:(NSUInteger)options {
    return [self buffer:n options:options placed:false offset:0];
}
- (id)newBufferWithLength:(NSUInteger)n options:(NSUInteger)options offset:(NSUInteger)offset {
    return [self buffer:n options:options placed:true offset:offset];
}
- (id)texture:(MTLTextureDescriptor *)desc placed:(bool)placed offset:(NSUInteger)offset {
    if (placed != (_type == 1) || !desc || desc.storageMode != _storageMode || desc.cpuCacheMode != _cpuCacheMode) return nil;
    IWSizeAndAlign sa = [_device heapTextureSizeAndAlignWithDescriptor:desc];
    @synchronized(self) {
        if (!sa.size || sa.size > _size - _used) return nil;
        IOSwineMetalTexture *t = [_device newTextureWithDescriptor:desc];
        if (!t || !iw_heap_reserve(&_ranges, _size, &t->_range, sa.size, sa.align, placed, offset)) return nil;
        t->_heap = self;
        _used += sa.size;
        return t;
    }
}
- (id)newTextureWithDescriptor:(MTLTextureDescriptor *)desc { return [self texture:desc placed:false offset:0]; }
- (id)newTextureWithDescriptor:(MTLTextureDescriptor *)desc offset:(NSUInteger)offset {
    return [self texture:desc placed:true offset:offset];
}
@end

@implementation IOSwineMetalBuffer
- (instancetype)initWithDevice:(IOSwineMetalDevice *)device length:(NSUInteger)n options:(NSUInteger)options {
    if (!(self = [super init]) || !adopt([IOSwineMetalBuffer class], "MTLBuffer")) return nil;
    _contents = calloc(1, n);
    if (!_contents) return nil;
    _device = device;
    _length = n;
    _resourceOptions = options;
    return self;
}
- (instancetype)initWithDevice:(IOSwineMetalDevice *)device bytesNoCopy:(void *)pointer length:(NSUInteger)n
                       options:(NSUInteger)options deallocator:(IWDeallocator)deallocator {
    if (!pointer || !n || !(self = [super init]) || !adopt([IOSwineMetalBuffer class], "MTLBuffer")) return nil;
    _contents = pointer;
    _external = true;
    _deallocator = [deallocator copy];
    _device = device;
    _length = n;
    _resourceOptions = options;
    return self;
}
- (NSUInteger)storageMode { return (_resourceOptions >> 4) & 0xf; }
- (NSUInteger)cpuCacheMode { return _resourceOptions & 0xf; }
- (NSUInteger)hazardTrackingMode { return (_resourceOptions >> 8) & 0x3; }
- (NSUInteger)allocatedSize { return _length; }
- (id)heap { return _heap; }
- (NSUInteger)heapOffset { return _range.offset; }
- (bool)isAliasable { return false; }
- (void)makeAliasable {}
- (NSUInteger)setPurgeableState:(NSUInteger)state { (void)state; return 2; /* MTLPurgeableStateNonVolatile */ }
- (NSUInteger)protectionOptions { return 0; }
- (IOSurfaceRef)iosurface { return NULL; }
- (uint64_t)gpuAddress { return (uint64_t)(uintptr_t)_contents; }
- (void)didModifyRange:(IWRange)range { (void)range; }
- (void)addDebugMarker:(NSString *)marker range:(IWRange)range { (void)marker; (void)range; }
- (void)removeAllDebugMarkers {}
- (int)setOwnerWithIdentity:(uint32_t)identity { (void)identity; return 0; }
- (void)setResponsibleProcess:(int)pid { (void)pid; }
- (void)waitUntilComplete {}
- (IOSwineMetalTexture *)newTextureWithDescriptor:(MTLTextureDescriptor *)desc offset:(NSUInteger)offset
                                      bytesPerRow:(NSUInteger)bytesPerRow {
    return [[IOSwineMetalTexture alloc] initWithBuffer:self descriptor:desc offset:offset bytesPerRow:bytesPerRow];
}
- (IOSwineMetalTexture *)newLinearTextureWithDescriptor:(MTLTextureDescriptor *)desc offset:(NSUInteger)offset
                                            bytesPerRow:(NSUInteger)bytesPerRow
                                          bytesPerImage:(NSUInteger)bytesPerImage {
    if (!desc) return nil;
    size_t bpp = iw_pixel_format_bpp(desc.pixelFormat);
    if (bytesPerImage && !iw_rows_fit_bpp(bytesPerImage, desc.width, desc.height, bytesPerRow, bpp)) return nil;
    return [self newTextureWithDescriptor:desc offset:offset bytesPerRow:bytesPerRow];
}
- (void)dealloc {
    [_heap releaseRange:&_range];
    if (_external) {
        if (_deallocator) _deallocator(_contents, _length);
    } else {
        free(_contents);
    }
}
@end

static const IWTextureSwizzle kIdentitySwizzle = {2, 3, 4, 5}; /* R, G, B, A */

static NSUInteger mipDimension(NSUInteger base, NSUInteger level) {
    NSUInteger d = level < 32 ? (base >> level) : 0;
    return d ? d : 1;
}

@implementation IOSwineMetalTexture
- (bool)configureCommon:(IOSwineMetalDevice *)device descriptor:(MTLTextureDescriptor *)desc bpp:(size_t *)outBpp {
    if (!desc) return false;
    _width = desc.width;
    _height = desc.height;
    _pixelFormat = desc.pixelFormat;
    size_t bpp = iw_pixel_format_bpp(_pixelFormat) ?: iw087_texel_bytes(_pixelFormat);
    NSUInteger type = desc.textureType, samples = desc.sampleCount, levels = desc.mipmapLevelCount;
    NSUInteger layers = desc.arrayLength, depth = desc.depth, maxLevels = 1;
    for (NSUInteger side = _width > _height ? _width : _height; side > 1; side >>= 1) ++maxLevels;
    bool extColor = device.hasExtended087 && iw087_color_format(_pixelFormat) && samples == 1 &&
                    levels >= 1 && levels <= maxLevels;
    bool shape = (type == Texture2D && samples == 1 && depth == 1 && levels >= 1 && levels <= maxLevels &&
                  layers == 1) ||
                 (type == Texture2DMultisample && samples == 4 && depth == 1 && levels == 1 && layers == 1) ||
                 (extColor && type == Texture1D && _height == 1 && depth == 1 && layers == 1) ||
                 (extColor && type == Texture1DArray && _height == 1 && depth == 1 && layers >= 1 &&
                  layers <= 2048) ||
                 (extColor && type == Texture2DArray && depth == 1 && layers >= 1 && layers <= 2048) ||
                 (extColor && type == Texture3D && depth >= 1 && depth <= 2048 && layers == 1) ||
                 (extColor && type == TextureCube && _width == _height && depth == 1 && layers == 1) ||
                 (extColor && type == TextureCubeArray && _width == _height && depth == 1 && layers >= 1 &&
                  layers <= 341);
    if (!bpp || !shape || desc.rotation != 0 ||
        (_pixelFormat == IW_RGB10A8_2P_XR10 && (!device.hasExtended087 || (desc.storageMode != 2 && desc.storageMode != 3))) ||
        !_width || !_height || _width > MaxTextureDimension || _height > MaxTextureDimension) {
        static const char *const k[] = {"fmt", "type", "w", "h", "d", "samples", "mips", "layers", "storage", "usage"};
        const uint64_t v[] = {_pixelFormat, type, _width, _height, depth, samples, levels, layers, desc.storageMode, desc.usage};
        iw_log_kv("tex-reject", k, v, 10);
        return false;
    }
    if (device.hasExtended087 &&
        (samples == 4 || iw087_depth_format(_pixelFormat) || iw087_stencil_format(_pixelFormat))) {
        if (!iw087_image_usage(&device->_caps, _pixelFormat, (uint32_t)samples, desc.usage,
                               (uint32_t)desc.storageMode)) {
            static const char *const k[] = {"fmt", "samples", "storage", "usage", "caps"};
            const uint64_t v[] = {_pixelFormat, samples, desc.storageMode, desc.usage,
                                  iw087_caps_usage(&device->_caps, _pixelFormat, (uint32_t)samples)};
            iw_log_kv("tex-caps-reject", k, v, 5);
            return false;
        }
    }
    _textureType = type;
    _sampleCount = samples;
    _mipLevels = levels;
    _arrayLength = layers;
    _depth = depth;
    _bpp = bpp;
    _device = device;
    _usage = desc.usage;
    _storageMode = desc.storageMode;
    _cpuCacheMode = desc.cpuCacheMode;
    _hazardTrackingMode = desc.hazardTrackingMode;
    _resourceOptions = (_cpuCacheMode & 0xf) | ((_storageMode & 0xf) << 4) | ((_hazardTrackingMode & 0x3) << 8);
    _framebufferOnly = desc.framebufferOnly;
    _swizzle = kIdentitySwizzle;
    *outBpp = bpp;
    return true;
}
- (instancetype)initWithDevice:(IOSwineMetalDevice *)device descriptor:(MTLTextureDescriptor *)desc
                       surface:(IOSurfaceRef)surface {
    if (!(self = [super init]) || !adopt([IOSwineMetalTexture class], "MTLTextureImplementation")) return nil;
    size_t bpp = 0;
    if (![self configureCommon:device descriptor:desc bpp:&bpp]) return nil;
    if (surface) {
        if (_textureType != Texture2D || _depth != 1 ||
            _width != IOSurfaceGetWidthOfPlane(surface, 0) || _height != IOSurfaceGetHeightOfPlane(surface, 0) ||
            _pixelFormat != BGRA8Unorm || IOSurfaceGetPixelFormat(surface) != 0x42475241u ||
            IOSurfaceGetBytesPerElementOfPlane(surface, 0) != 4 || IOSurfaceGetPlaneCount(surface) > 1 ||
            IOSurfaceGetCompressionTypeOfPlane(surface, 0) != 0 ||
            (!device.hasExtended087 && _width * _height * 4 > IW_MAX_MESSAGE - 12)) return nil;
        _iosurface = (IOSurfaceRef)CFRetain(surface);
        _cpuDirty = true;
    } else {
        if (!(_storageMode == 0 || _storageMode == 2 || _storageMode == 3)) return nil;
        if (_width > MaxBufferLength / bpp || _height > MaxBufferLength / (_width * bpp)) return nil;
        size_t stride = _width * bpp;
        size_t total = _height * stride;
        NSUInteger resLayers = self.residentLayerCount;
        if (total > MaxBufferLength / resLayers) return nil;
        bool skipShadow = device.hasExtended087 &&
                          (_storageMode == 3 || _storageMode == 2 || _sampleCount == 4 ||
                           iw087_depth_format(_pixelFormat) || iw087_stencil_format(_pixelFormat) ||
                           _textureType != Texture2D);
        if (!skipShadow) {
            if (!device.hasExtended087 && (_pixelFormat == BGRA8Unorm || _pixelFormat == 70) &&
                total > IW_MAX_MESSAGE - 12)
                return nil;
            _pixels = calloc(_height, stride);
            if (!_pixels) return nil;
            _stride = stride;
            _storageBytes = total;
            _cpuDirty = true;
        }
    }
    return self;
}
- (instancetype)initWithBuffer:(IOSwineMetalBuffer *)buffer descriptor:(MTLTextureDescriptor *)desc
                        offset:(NSUInteger)offset bytesPerRow:(NSUInteger)bytesPerRow {
    if (!buffer || !(self = [super init]) || !adopt([IOSwineMetalTexture class], "MTLTextureImplementation"))
        return nil;
    size_t bpp = 0;
    if (![self configureCommon:buffer.device descriptor:desc bpp:&bpp]) return nil;
    if (offset > buffer.length || !iw_rows_fit_bpp(buffer.length - offset, _width, _height, bytesPerRow, bpp))
        return nil;
    _buffer = buffer;
    _bufferOffset = offset;
    _bufferBytesPerRow = bytesPerRow;
    _pixels = (uint8_t *)buffer.contents + offset;
    _stride = bytesPerRow;
    _storageBytes = buffer.length - offset;
    _external = true;
    _cpuDirty = true;
    _storageMode = buffer.storageMode;
    _cpuCacheMode = buffer.cpuCacheMode;
    _hazardTrackingMode = buffer.hazardTrackingMode;
    _resourceOptions = buffer.resourceOptions;
    return self;
}
- (instancetype)initWithDevice:(IOSwineMetalDevice *)device bytesNoCopy:(void *)pointer length:(NSUInteger)length
                    descriptor:(MTLTextureDescriptor *)desc deallocator:(IWDeallocator)deallocator {
    if (!pointer || !length || !(self = [super init]) ||
        !adopt([IOSwineMetalTexture class], "MTLTextureImplementation"))
        return nil;
    size_t bpp = 0;
    if (![self configureCommon:device descriptor:desc bpp:&bpp]) return nil;
    if (_storageMode != 0 || _width > SIZE_MAX / bpp) return nil;
    size_t stride = _width * bpp;
    if (!iw_rows_fit_bpp(length, _width, _height, stride, bpp)) return nil;
    _pixels = pointer;
    _stride = stride;
    _storageBytes = length;
    _external = true;
    _cpuDirty = true;
    _deallocator = [deallocator copy];
    return self;
}
- (instancetype)initWithParent:(IOSwineMetalTexture *)parent pixelFormat:(NSUInteger)pixelFormat
                   textureType:(NSUInteger)textureType levels:(IWRange)levels slices:(IWRange)slices
                       swizzle:(IWTextureSwizzle)swizzle {
    if (!parent || textureType != Texture2D || levels.location != 0 || levels.length != 1 ||
        slices.location != 0 || slices.length != 1 || iw_pixel_format_bpp(pixelFormat) != parent->_bpp ||
        !(self = [super init]) || !adopt([IOSwineMetalTexture class], "MTLTextureImplementation"))
        return nil;
    _parentTexture = parent;
    _device = parent->_device;
    _width = parent->_width;
    _height = parent->_height;
    _bpp = parent->_bpp;
    _textureType = textureType;
    _sampleCount = parent->_sampleCount ?: 1;
    _mipLevels = 1;
    _arrayLength = 1;
    _depth = parent->_depth ?: 1;
    _pixelFormat = pixelFormat;
    _usage = parent->_usage;
    _storageMode = parent->_storageMode;
    _cpuCacheMode = parent->_cpuCacheMode;
    _hazardTrackingMode = parent->_hazardTrackingMode;
    _resourceOptions = parent->_resourceOptions;
    _framebufferOnly = parent->_framebufferOnly;
    _swizzle = swizzle;
    if (parent->_iosurface) {
        _iosurface = (IOSurfaceRef)CFRetain(parent->_iosurface);
    } else {
        _pixels = parent->_pixels;
        _stride = parent->_stride;
        _storageBytes = parent->_storageBytes;
        _external = true;
    }
    _cpuDirty = (_pixels != NULL || _iosurface != NULL);
    return self;
}
- (void)dealloc {
    [_heap releaseRange:&_range];
    if (_external) {
        if (_deallocator) _deallocator(_pixels, _storageBytes);
    } else {
        free(_pixels);
    }
    if (_iosurface) CFRelease(_iosurface);
}
- (NSUInteger)textureType { return _textureType; }
- (NSUInteger)depth { return _depth ?: 1; }
- (NSUInteger)mipmapLevelCount { return _mipLevels ?: 1; }
- (NSUInteger)arrayLength { return _arrayLength ?: 1; }
- (NSUInteger)residentLayerCount {
    if (_textureType == Texture3D) return _depth ?: 1;
    if (_textureType == TextureCube || _textureType == TextureCubeArray) return (_arrayLength ?: 1) * 6;
    return _arrayLength ?: 1;
}
- (NSUInteger)sampleCount { return _sampleCount ?: 1; }
- (NSUInteger)iosurfacePlane { return 0; }
- (NSUInteger)allocatedSize {
    if (_iosurface) return IOSurfaceGetAllocSize(_iosurface);
    if (_storageBytes) return _storageBytes;
    return _width * _height * _bpp * (_sampleCount ?: 1) * self.residentLayerCount;
}
- (NSUInteger)cpuCacheMode { return _cpuCacheMode; }
- (NSUInteger)hazardTrackingMode { return _hazardTrackingMode; }
- (NSUInteger)resourceOptions { return _resourceOptions; }
- (id)heap { return _heap ?: (_parentTexture ? _parentTexture.heap : _buffer.heap); }
- (NSUInteger)heapOffset { return _heap ? _range.offset : (_parentTexture ? _parentTexture.heapOffset : _buffer.heapOffset + _bufferOffset); }
- (bool)isAliasable { return false; }
- (void)makeAliasable {}
- (NSUInteger)setPurgeableState:(NSUInteger)state { (void)state; return 2; }
- (NSUInteger)protectionOptions { return 0; }
- (int)setOwnerWithIdentity:(uint32_t)identity { (void)identity; return 0; }
- (void)setResponsibleProcess:(int)pid { (void)pid; }
- (void)waitUntilComplete {}
- (id)buffer { return _buffer; }
- (NSUInteger)bufferOffset { return _bufferOffset; }
- (NSUInteger)bufferBytesPerRow { return _bufferBytesPerRow; }
- (id)rootResource { return _parentTexture ? [_parentTexture rootResource] : (_buffer ? (id)_buffer : (id)self); }
- (id)parentTexture { return _parentTexture; }
- (NSUInteger)parentRelativeLevel { return 0; }
- (NSUInteger)parentRelativeSlice { return 0; }
- (bool)allowGPUOptimizedContents { return false; }
- (bool)isCompressed { return false; }
- (bool)isDrawable { return _iosurface != NULL; }
- (bool)isShareable { return _iosurface != NULL; }
- (bool)isSparse { return false; }
- (NSUInteger)compressionType { return 0; }
- (NSUInteger)rotation { return 0; }
- (NSUInteger)sparseTextureTier { return 0; }
- (NSUInteger)firstMipmapInTail { return 0; }
- (NSUInteger)tailSizeInBytes { return 0; }
- (IWTextureSwizzle)swizzle { return _swizzle; }
- (struct MTLResourceID)gpuResourceID { return (struct MTLResourceID){(uint64_t)(uintptr_t)self}; }
- (uint64_t)uniqueIdentifier { return (uint64_t)(uintptr_t)self; }
- (id)newSharedTextureHandle { return nil; }
- (IOSwineMetalTexture *)newTextureViewWithPixelFormat:(NSUInteger)pixelFormat {
    return [[IOSwineMetalTexture alloc] initWithParent:self pixelFormat:pixelFormat textureType:Texture2D
                                                levels:(IWRange){0, 1} slices:(IWRange){0, 1} swizzle:_swizzle];
}
- (IOSwineMetalTexture *)newTextureViewWithPixelFormat:(NSUInteger)pixelFormat textureType:(NSUInteger)textureType
                                                levels:(IWRange)levels slices:(IWRange)slices {
    return [[IOSwineMetalTexture alloc] initWithParent:self pixelFormat:pixelFormat textureType:textureType
                                                levels:levels slices:slices swizzle:_swizzle];
}
- (IOSwineMetalTexture *)newTextureViewWithPixelFormat:(NSUInteger)pixelFormat textureType:(NSUInteger)textureType
                                                levels:(IWRange)levels slices:(IWRange)slices
                                               swizzle:(IWTextureSwizzle)swizzle {
    return [[IOSwineMetalTexture alloc] initWithParent:self pixelFormat:pixelFormat textureType:textureType
                                                levels:levels slices:slices swizzle:swizzle];
}
- (IOSwineMetalTexture *)newTextureViewWithDescriptor:(MTLTextureViewDescriptor *)desc {
    if (!desc) return nil;
    return [[IOSwineMetalTexture alloc] initWithParent:self pixelFormat:desc.pixelFormat textureType:desc.textureType
                                                levels:desc.levelRange slices:desc.sliceRange swizzle:desc.swizzle];
}
- (NSString *)formattedDescription:(NSUInteger)indent { (void)indent; return self.description; }
- (IOSwineMetalTexture *)residentRoot {
    return _parentTexture && _parentTexture.pixelFormat == _pixelFormat ? [_parentTexture residentRoot] : self;
}
- (bool)hasResident {
    IOSwineMetalTexture *root = [self residentRoot];
    @synchronized(root) {
        return root->_resident != nil;
    }
}
- (bool)isGpuDirty {
    IOSwineMetalTexture *root = [self residentRoot];
    @synchronized(root) {
        return root->_resident != nil && root->_gpuDirty;
    }
}
- (void)markResidentWritten {
    IOSwineMetalTexture *root = [self residentRoot];
    @synchronized(_device) {
        @synchronized(root) {
            root->_gpuDirty = true;
            root->_cpuDirty = false;
            root->_sample = nil;
        }
    }
}
- (void)invalidateSample {
    IOSwineMetalTexture *root = [self residentRoot];
    @synchronized(_device) {
        @synchronized(root) {
            root->_sample = nil;
        }
    }
}
- (bool)uploadResidentLevel:(uint32_t)level slice:(uint32_t)slice x:(uint32_t)x y:(uint32_t)y
                      width:(uint32_t)w height:(uint32_t)h bytes:(const uint8_t *)src stride:(size_t)stride {
    IOSwineMetalTexture *root = [self residentRoot];
    if (!w || !h) return true;
    if (!root->_resident || !src || !root->_bpp || w > SIZE_MAX / root->_bpp) return false;
    size_t rowBytes = (size_t)w * root->_bpp;
    if (stride < rowBytes || rowBytes > IW_MAX_MESSAGE - 64) return false;
    size_t maxRows = (IW_MAX_MESSAGE - 64) / rowBytes;
    if (!maxRows) return false;
    uint32_t handle = root->_resident.handle;
    for (uint32_t row = 0; row < h; ) {
        uint32_t chunk = (h - row) > maxRows ? (uint32_t)maxRows : (h - row);
        size_t n = (size_t)chunk * rowBytes;
        IWBytes req = {0};
        bool ok = false;
        if (stride == rowBytes) {
            ok = iw087_append_write_req(&req.data, &req.size, &req.capacity, (IW087Ref){handle, level, slice},
                                        x, y + row, w, chunk, src + (size_t)row * stride, n);
        } else {
            uint32_t head[] = {handle, level, slice, x, y + row, w, chunk, (uint32_t)n};
            ok = iw_append(&req, head, sizeof(head));
            for (uint32_t r = 0; ok && r < chunk; ++r)
                ok = iw_append(&req, src + (size_t)(row + r) * stride, rowBytes);
        }
        if (ok) ok = [_device emptyReplyOp:IW087_WRITE bytes:req.data length:req.size];
        iw_free(&req);
        if (!ok) return false;
        row += chunk;
    }
    return true;
}
- (bool)downloadResidentLevel:(uint32_t)level slice:(uint32_t)slice x:(uint32_t)x y:(uint32_t)y
                        width:(uint32_t)w height:(uint32_t)h into:(uint8_t *)dst stride:(size_t)stride {
    IOSwineMetalTexture *root = [self residentRoot];
    if (!w || !h) return true;
    if (!root->_resident || !dst || !root->_bpp || w > SIZE_MAX / root->_bpp) return false;
    size_t rowBytes = (size_t)w * root->_bpp;
    if (stride < rowBytes || rowBytes > IW_MAX_MESSAGE) return false;
    size_t maxRows = IW_MAX_MESSAGE / rowBytes;
    if (!maxRows) return false;
    uint32_t handle = root->_resident.handle;
    for (uint32_t row = 0; row < h; ) {
        uint32_t chunk = (h - row) > maxRows ? (uint32_t)maxRows : (h - row);
        size_t expect = (size_t)chunk * rowBytes;
        IWBytes req = {0}, reply = {0};
        bool ok = iw087_append_read_req(&req.data, &req.size, &req.capacity, (IW087Ref){handle, level, slice},
                                        x, y + row, w, chunk) &&
                  [_device requestBytesOp:IW087_READ bytes:req.data length:req.size reply:&reply] &&
                  reply.size == expect;
        if (ok) {
            for (uint32_t r = 0; r < chunk; ++r)
                __builtin_memcpy(dst + (size_t)(row + r) * stride, reply.data + (size_t)r * rowBytes, rowBytes);
        }
        iw_free(&req);
        iw_free(&reply);
        if (!ok) {
            iw_log_err("resident-read", "IW087_READ", "resident download failed", [_device lastClientError]);
            return false;
        }
        row += chunk;
    }
    return true;
}
- (uint32_t)ensureResidentWithLoad:(bool)needContents retaining:(NSMutableArray *)keep {
    IOSwineMetalTexture *root = [self residentRoot];
    if (root != self) return [root ensureResidentWithLoad:needContents retaining:keep];
    @synchronized(_device) {
        @synchronized(self) {
            if (!_device.hasExtended087) return 0;
            if (!_resident) {
                uint32_t storage = _storageMode == 3 ? 3u : (_storageMode == 2 ? 2u : 0u);
                uint32_t usage = iw087_image_usage(&_device->_caps, _pixelFormat, (uint32_t)self.sampleCount,
                                                   _usage, storage);
                if (!usage) return 0;
                IWBytes req = {0};
                uint32_t h = iw087_append_image_req(&req.data, &req.size, &req.capacity, (uint32_t)_pixelFormat,
                                                    (uint32_t)_width, (uint32_t)_height,
                                                    (uint32_t)self.mipmapLevelCount, (uint32_t)self.residentLayerCount,
                                                    (uint32_t)self.sampleCount, usage, storage)
                                 ? [_device requestWordOp:IW087_IMAGE bytes:req.data length:req.size error:NULL]
                                 : 0;
                iw_free(&req);
                if (!h) {
                    iw_log_err("ensure-resident", "IW087_IMAGE", "helper image allocation failed",
                               [_device lastClientError]);
                    return 0;
                }
                _resident = [[IOSwineMetalRemoteObject alloc] initWithDevice:_device handle:h];
                _residentUsage = usage;
                _gpuDirty = false;
                _cpuDirty = (_pixels != NULL || _iosurface != NULL);
            }
            if (needContents && !_gpuDirty && iw087_color_format(_pixelFormat) && self.sampleCount == 1 &&
                _storageMode != 3 && (_pixels || _iosurface)) {
                bool stale = _cpuDirty || _buffer != nil || _external || _parentTexture != nil ||
                             (_iosurface && IOSurfaceGetSeed(_iosurface) != _residentSeed);
                if (stale) {
                    uint32_t seed = 0, *pSeed = &seed;
                    bool ok = [self withLockedImage:^bool(IWImage image) {
                        if (self->_iosurface) *pSeed = IOSurfaceGetSeed(self->_iosurface);
                        return [self uploadResidentLevel:0 slice:0 x:0 y:0 width:(uint32_t)image.width
                                                  height:(uint32_t)image.height bytes:image.bytes stride:image.stride];
                    } readOnly:true];
                    if (!ok) return 0;
                    _cpuDirty = false;
                    if (_iosurface) _residentSeed = seed;
                }
            }
            if (keep) [keep addObject:_resident];
            return _resident.handle;
        }
    }
}
- (bool)syncResidentToCPU {
    IOSwineMetalTexture *root = [self residentRoot];
    if (root != self) return [root syncResidentToCPU];
    @synchronized(_device) {
        @synchronized(self) {
            if (!_gpuDirty || !_resident || (!_pixels && !_iosurface)) return true;
            return [self withLockedImage:^bool(IWImage image) {
                return image.bytes != NULL && self != nil;
            } readOnly:true];
        }
    }
}
- (bool)withLockedImage:(bool (^)(IWImage))operation readOnly:(bool)readOnly {
    IOSwineMetalTexture *root = [self residentRoot];
    @synchronized(_device) {
        @synchronized(self) {
            if (!readOnly) { _sample = nil; root->_sample = nil; }
            if (!_iosurface) {
                if (!_pixels) return false;
                if (root->_gpuDirty && root->_resident && _bpp == root->_bpp) {
                    if (![root downloadResidentLevel:0 slice:0 x:0 y:0 width:(uint32_t)_width height:(uint32_t)_height
                                                into:_pixels stride:_stride])
                        return false;
                    root->_gpuDirty = false;
                    root->_cpuDirty = false;
                }
                bool ok = operation((IWImage){_pixels, _storageBytes, _stride, _width, _height});
                if (ok && !readOnly) { root->_cpuDirty = true; root->_gpuDirty = false; }
                return ok;
            }
            bool needResident = root->_gpuDirty && root->_resident != nil;
            uint32_t flags = readOnly && !_deferred && !needResident ? 1u : 0u;
            if (IOSurfaceLock(_iosurface, flags, NULL)) return false;
            bool ok = false;
            bool downloadedResident = false;
            @try {
                size_t length = IOSurfaceGetAllocSize(_iosurface), offset = IOSurfaceGetOffsetOfPlane(_iosurface, 0);
                uint8_t *plane = IOSurfaceGetBaseAddressOfPlane(_iosurface, 0);
                if (offset <= length && plane) {
                    IWImage view = {plane, length - offset, IOSurfaceGetBytesPerRowOfPlane(_iosurface,0), _width, _height};
                    // A producer which changed the surface after this render owns
                    // the newer bytes. Never overwrite them with the saved frame.
                    bool download = _deferred && IOSurfaceGetSeed(_iosurface) == _deferredSeed;
                    ok = !download || [_device readSnapshot:_deferred.handle into:view];
                    if (ok) _deferred = nil;
                    if (ok && needResident) {
                        ok = [root downloadResidentLevel:0 slice:0 x:0 y:0 width:(uint32_t)_width
                                                  height:(uint32_t)_height into:plane stride:view.stride];
                        if (ok) {
                            root->_gpuDirty = false;
                            root->_cpuDirty = false;
                            downloadedResident = true;
                        }
                    }
                    if (ok) ok = operation(view);
                }
            } @finally {
                if (IOSurfaceUnlock(_iosurface, flags, NULL)) ok = false;
            }
            if (ok) {
                if (!readOnly) {
                    root->_cpuDirty = true;
                    root->_gpuDirty = false;
                } else if (downloadedResident) {
                    root->_residentSeed = IOSurfaceGetSeed(_iosurface);
                }
            }
            return ok;
        }
    }
}
- (bool)scanoutPass:(IWPass)pass draws:(const IWBytes *)draws {
    @synchronized(_device) {
        @synchronized(self) {
            uint32_t seed = IOSurfaceGetSeed(_iosurface), handle = 0;
            if (![_device scanout:pass draws:draws readback:NULL deferred:_framebufferOnly ? NULL : &handle]) return false;
            _sample = nil;
            _deferred = handle ? [[IOSwineMetalRemoteObject alloc] initWithDevice:_device handle:handle] : nil;
            _deferredSeed = seed;
            return true;
        }
    }
}
- (void)replaceRegion:(IWRegion)region mipmapLevel:(NSUInteger)level slice:(NSUInteger)slice
            withBytes:(const void *)bytes bytesPerRow:(NSUInteger)row bytesPerImage:(NSUInteger)imageBytes {
    bool is3D = _textureType == Texture3D;
    NSUInteger maxSlices = self.residentLayerCount;
    if (level >= self.mipmapLevelCount || (is3D ? slice != 0 : slice >= maxSlices) ||
        _framebufferOnly || self.sampleCount != 1 || _storageMode == 3 || !bytes)
        return;
    NSUInteger mw = mipDimension(_width, level), mh = mipDimension(_height, level);
    NSUInteger md = is3D ? mipDimension(self.depth, level) : 1;
    if (region.origin.x > mw || region.size.width > mw - region.origin.x ||
        region.origin.y > mh || region.size.height > mh - region.origin.y ||
        region.origin.z > md || region.size.depth > md - region.origin.z)
        return;
    if (!region.size.width || !region.size.height || !region.size.depth) return;
    NSUInteger effRow = (!row && region.size.height == 1 &&
                         (_textureType == Texture1D || _textureType == Texture1DArray))
                            ? region.size.width * _bpp
                            : row;
    if (!iw_rows_fit_bpp(SIZE_MAX, region.size.width, region.size.height, effRow, _bpp)) return;
    if (effRow && region.size.height > SIZE_MAX / effRow) return;
    size_t minImage = (size_t)region.size.height * effRow;
    size_t effImage = imageBytes ? imageBytes : minImage;
    if (region.size.depth > 1 && effImage < minImage) return;
    IOSwineMetalTexture *root = [self residentRoot];
    if (_device.hasExtended087 && iw087_color_format(_pixelFormat) &&
        ([root hasResident] || level > 0 || slice > 0 || region.origin.z > 0 || region.size.depth > 1 ||
         _textureType != Texture2D || (!_pixels && !_iosurface))) {
        @synchronized(_device) {
            @synchronized(root) {
                bool fullLevel0 = (level == 0 && slice == 0 && _textureType == Texture2D &&
                                   region.origin.x == 0 && region.origin.y == 0 &&
                                   region.size.width == mw && region.size.height == mh);
                if (![root ensureResidentWithLoad:!fullLevel0 retaining:nil]) return;
                bool ok = true;
                for (NSUInteger z = 0; ok && z < region.size.depth; ++z) {
                    uint32_t targetSlice = (uint32_t)(is3D ? (region.origin.z + z) : slice);
                    const uint8_t *sliceBytes = (const uint8_t *)bytes + z * effImage;
                    ok = [root uploadResidentLevel:(uint32_t)level slice:targetSlice
                                                 x:(uint32_t)region.origin.x y:(uint32_t)region.origin.y
                                             width:(uint32_t)region.size.width height:(uint32_t)region.size.height
                                             bytes:sliceBytes stride:effRow];
                }
                if (ok) {
                    root->_gpuDirty = true;
                    root->_cpuDirty = false;
                    root->_sample = nil;
                }
            }
        }
        return;
    }
    if (level || slice || region.origin.z || region.size.depth != 1) return;
    [self withLockedImage:^bool(IWImage image) {
        return iw_replace_region_bpp(image, self->_bpp, region, bytes, effRow);
    } readOnly:false];
}
- (void)replaceRegion:(IWRegion)region mipmapLevel:(NSUInteger)level withBytes:(const void *)bytes bytesPerRow:(NSUInteger)row {
    [self replaceRegion:region mipmapLevel:level slice:0 withBytes:bytes bytesPerRow:row bytesPerImage:0];
}
- (void)getBytes:(void *)bytes bytesPerRow:(NSUInteger)row bytesPerImage:(NSUInteger)imageBytes
      fromRegion:(IWRegion)region mipmapLevel:(NSUInteger)level slice:(NSUInteger)slice {
    bool is3D = _textureType == Texture3D;
    NSUInteger maxSlices = self.residentLayerCount;
    if (level >= self.mipmapLevelCount || (is3D ? slice != 0 : slice >= maxSlices) ||
        _framebufferOnly || self.sampleCount != 1 || _storageMode == 3 || !bytes)
        return;
    NSUInteger mw = mipDimension(_width, level), mh = mipDimension(_height, level);
    NSUInteger md = is3D ? mipDimension(self.depth, level) : 1;
    if (region.origin.x > mw || region.size.width > mw - region.origin.x ||
        region.origin.y > mh || region.size.height > mh - region.origin.y ||
        region.origin.z > md || region.size.depth > md - region.origin.z)
        return;
    if (!region.size.width || !region.size.height || !region.size.depth) return;
    NSUInteger effRow = (!row && region.size.height == 1 &&
                         (_textureType == Texture1D || _textureType == Texture1DArray))
                            ? region.size.width * _bpp
                            : row;
    if (!iw_rows_fit_bpp(SIZE_MAX, region.size.width, region.size.height, effRow, _bpp)) return;
    if (effRow && region.size.height > SIZE_MAX / effRow) return;
    size_t minImage = (size_t)region.size.height * effRow;
    size_t effImage = imageBytes ? imageBytes : minImage;
    if (region.size.depth > 1 && effImage < minImage) return;
    IOSwineMetalTexture *root = [self residentRoot];
    if (_device.hasExtended087 && iw087_color_format(_pixelFormat) &&
        ([root isGpuDirty] || level > 0 || slice > 0 || region.origin.z > 0 || region.size.depth > 1 ||
         _textureType != Texture2D || (!_pixels && !_iosurface))) {
        @synchronized(_device) {
            @synchronized(root) {
                if (![root ensureResidentWithLoad:true retaining:nil]) return;
                for (NSUInteger z = 0; z < region.size.depth; ++z) {
                    uint32_t targetSlice = (uint32_t)(is3D ? (region.origin.z + z) : slice);
                    uint8_t *sliceBytes = (uint8_t *)bytes + z * effImage;
                    if (![root downloadResidentLevel:(uint32_t)level slice:targetSlice
                                                   x:(uint32_t)region.origin.x y:(uint32_t)region.origin.y
                                               width:(uint32_t)region.size.width height:(uint32_t)region.size.height
                                                into:sliceBytes stride:effRow])
                        break;
                }
            }
        }
        return;
    }
    if (level || slice || region.origin.z || region.size.depth != 1) return;
    [self withLockedImage:^bool(IWImage image) {
        return iw_get_bytes_bpp(image, self->_bpp, region, bytes, effRow);
    } readOnly:true];
}
- (void)getBytes:(void *)bytes bytesPerRow:(NSUInteger)row fromRegion:(IWRegion)region mipmapLevel:(NSUInteger)level {
    [self getBytes:bytes bytesPerRow:row bytesPerImage:0 fromRegion:region mipmapLevel:level slice:0];
}
- (IOSwineMetalRemoteObject *)sampleSnapshot {
    @synchronized(_device) {
        @synchronized(self) {
            if (_pixelFormat != BGRA8Unorm && _pixelFormat != 70) return nil;
            bool ok = [self withLockedImage:^bool(IWImage image) {
                // Read the seed under the same surface lock as the pixel snapshot.
                uint32_t seed = self->_iosurface ? IOSurfaceGetSeed(self->_iosurface) : 0;
                if (!self->_sample || self->_buffer || self->_parentTexture || self->_sampleSeed != seed) {
                    IWBytes req = {0};
                    uint32_t h = iw_texture_packet(&req,image,(uint32_t)self->_pixelFormat) ?
                        [self->_device requestWord:IW_TEXTURE bytes:req.data length:req.size error:NULL] : 0;
                    iw_free(&req);
                    if (!h) return false;
                    self->_sample = [[IOSwineMetalRemoteObject alloc] initWithDevice:self->_device handle:h];
                    self->_sampleSeed = seed;
                }
                return true;
            } readOnly:true];
            return ok ? _sample : nil;
        }
    }
}
@end

typedef bool (^IWWork)(void);
@class IOSwineMetalEncoder;
@interface IOSwineMetalCommandBuffer : _MTLObjectWithLabel {
    NSCondition *_condition;
    NSMutableArray *_operations, *_presentations, *_iosurfaceWrites, *_scheduledHandlers, *_completedHandlers;
    NSMutableDictionary *_userDictionary;
    enum IWStatus _status;
    NSError *_error;
    bool _encoderOpen;
    bool _retainedReferences;
    NSUInteger _errorOptions;
    NSUInteger _protectionOptions;
    NSUInteger _renderCount;
    bool _scannedOut, _multipleBlitSources;
    IOSwineMetalTexture *_blitSource;
    /* Sole presented texture while commit runs its operations; _presentations is already nil. */
    IOSwineMetalTexture *_scanoutCandidate;
}
@property(readonly) IOSwineMetalCommandQueue *commandQueue;
- (instancetype)initWithQueue:(IOSwineMetalCommandQueue *)queue retainedReferences:(bool)retained
                 errorOptions:(NSUInteger)errorOptions;
- (instancetype)initWithQueue:(IOSwineMetalCommandQueue *)queue;
- (void)record:(IWWork)work;
- (void)finishEncoder;
- (void)recordError:(NSString *)reason;
- (bool)canScanout:(IOSwineMetalTexture *)texture pass:(IWPass)pass;
- (void)markReadback:(IOSwineMetalTexture *)texture;
- (void)markIOSurfaceWrite:(IOSwineMetalTexture *)texture;
- (bool)needsReadback:(IOSwineMetalTexture *)texture;
- (void)didScanout;
@end

@implementation IOSwineMetalCommandQueue
+ (void)initialize {
    adopt(self, "MTLCommandQueue");
    adopt(self, "MTLCommandQueueSPI");
}
- (instancetype)initWithDevice:(IOSwineMetalDevice *)device {
    if (!(self = [super init])) return nil;
    _device = device;
    /* MTLIOAccelCommandQueue initWithDevice:descriptor: on 23G90. */
    _gpuPriority = 1;
    _backgroundGPUPriority = 3;
    return self;
}
- (uint64_t)getGPUPriority { return _gpuPriority; }
- (uint64_t)getBackgroundGPUPriority { return _backgroundGPUPriority; }
/* All submissions share one fixed Vulkan queue. As on 23G90, an unsupported
 * change returns false and leaves the queue's effective priority intact. */
- (bool)setGPUPriority:(uint64_t)priority { return priority == _gpuPriority; }
- (bool)setGPUPriority:(uint64_t)priority offset:(uint16_t)offset { (void)offset; return priority == _gpuPriority; }
- (bool)setBackgroundGPUPriority:(uint64_t)priority { return priority == _backgroundGPUPriority; }
- (bool)setBackgroundGPUPriority:(uint64_t)priority offset:(uint16_t)offset {
    (void)offset;
    return priority == _backgroundGPUPriority;
}
- (void)setSubmissionQueue:(id)queue { (void)queue; }
- (void)setCompletionQueue:(id)queue { (void)queue; }
- (void)insertDebugCaptureBoundary {}
- (void)finish {
    if (_device.remote) [_device sync];
}
- (IOSwineMetalCommandBuffer *)newCommandBuffer { return [[IOSwineMetalCommandBuffer alloc] initWithQueue:self]; }
- (IOSwineMetalCommandBuffer *)commandBuffer { return [self newCommandBuffer]; }
- (IOSwineMetalCommandBuffer *)commandBufferWithUnretainedReferences {
    return [[IOSwineMetalCommandBuffer alloc] initWithQueue:self retainedReferences:false errorOptions:0];
}
- (IOSwineMetalCommandBuffer *)commandBufferWithDescriptor:(MTLCommandBufferDescriptor *)desc {
    if (!desc) return [self newCommandBuffer];
    return [[IOSwineMetalCommandBuffer alloc] initWithQueue:self retainedReferences:desc.retainedReferences
                                               errorOptions:desc.errorOptions];
}
@end

@interface IOSwineMetalEncoder : _MTLObjectWithLabel
@property(readonly) IOSwineMetalCommandBuffer *command;
- (instancetype)initWithCommand:(IOSwineMetalCommandBuffer *)command;
@end
@implementation IOSwineMetalEncoder
- (instancetype)initWithCommand:(IOSwineMetalCommandBuffer *)command {
    if ((self = [super init])) _command = command;
    return self;
}
- (id)device { return _command.commandQueue.device; }
- (void)insertDebugSignpost:(NSString *)string { (void)string; }
- (void)pushDebugGroup:(NSString *)string { (void)string; }
- (void)popDebugGroup {}
- (void)endEncoding { [_command finishEncoder]; _command = nil; }
@end
typedef struct {
    double x, y, width, height, near, far;
} IWViewport;
typedef struct {
    NSUInteger x, y, width, height;
} IWScissor;
/* A draw retains buffer bindings until submission, but set*Bytes takes its
 * copy immediately. Metal indices are independent for each shader stage. */
@interface IOSwineMetalDraw : NSObject {
  @public
    IWDraw draw;
    IOSwineMetalPipeline *pipeline;
    id resources[2][IW_SLOTS];
    NSUInteger offsets[2][IW_SLOTS];
    IOSwineMetalTexture *textures[IW_TEXTURE_SLOTS];
    IOSwineMetalSampler *samplers[IW_SAMPLER_SLOTS];
    float blendColor[4];
    bool hasBlendColor;
    /* Wave 13 state the legacy IWDraw cannot carry, snapshotted per draw. */
    IW087Draw ext;
    NSData *indices;
    IOSwineMetalTexture *vertexTextures[IW_TEXTURE_SLOTS];
    IOSwineMetalSampler *vertexSamplers[IW_SAMPLER_SLOTS];
}
- (bool)appendTo:(IWBytes *)packet extended:(bool *)extended retaining:(NSMutableArray *)samples;
- (bool)appendExtendedTo:(IWBytes *)packet retaining:(NSMutableArray *)samples;
- (bool)needsExtendedHelper;
@end
@implementation IOSwineMetalDraw
- (bool)appendTo:(IWBytes *)packet extended:(bool *)extended retaining:(NSMutableArray *)samples {
    IWDraw h = draw;
    h.pipeline = pipeline.handle;
    for (unsigned i = 0; i < IW_TEXTURE_SLOTS; ++i) h.bindings += textures[i] != nil;
    for (unsigned i = 0; i < IW_SAMPLER_SLOTS; ++i) h.bindings += samplers[i] != nil;
    h.bindings += hasBlendColor;
    if (h.bindings) *extended = true;
    for (unsigned s = 0; s < 2; ++s)
        for (unsigned i = 0; i < IW_SLOTS; ++i)
            if (resources[s][i])
                ++h.bindings;
    if (!iw_append(packet, &h, sizeof(h)))
        return false;
    if (hasBlendColor) {
        IWBinding b = {IW_BLEND_COLOR, 0, sizeof(blendColor)};
        if (!iw_append(packet,&b,sizeof(b)) || !iw_append(packet,blendColor,sizeof(blendColor))) return false;
    }
    for (unsigned i = 0; i < IW_TEXTURE_SLOTS; ++i) {
        if (!textures[i]) continue;
        IOSwineMetalRemoteObject *sample = [textures[i] sampleSnapshot];
        if (!sample) return false;
        [samples addObject:sample];
        uint32_t h = sample.handle;
        IWBinding b = {IW_FRAGMENT_TEXTURE, i, sizeof(h)};
        if (!iw_append(packet,&b,sizeof(b)) || !iw_append(packet,&h,sizeof(h))) return false;
    }
    for (unsigned i = 0; i < IW_SAMPLER_SLOTS; ++i) {
        if (!samplers[i]) continue;
        uint32_t h = samplers[i].handle;
        IWBinding b = {IW_FRAGMENT_SAMPLER, i, sizeof(h)};
        if (!iw_append(packet,&b,sizeof(b)) || !iw_append(packet,&h,sizeof(h))) return false;
    }
    for (unsigned s = 0; s < 2; ++s)
        for (unsigned i = 0; i < IW_SLOTS; ++i) {
            id r = resources[s][i];
            if (!r)
                continue;
            size_t n;
            const uint8_t *p;
            if ([r isKindOfClass:[IOSwineMetalBuffer class]]) {
                IOSwineMetalBuffer *buf = r;
                n = buf.length - offsets[s][i];
                p = (uint8_t *)buf.contents + offsets[s][i];
            } else {
                NSData *data = r;
                n = data.length;
                p = data.bytes;
            }
            IWBinding b = {s + 1, i, (uint32_t)n};
            if (!iw_append(packet, &b, sizeof(b)) || !iw_append(packet, p, n))
                return false;
        }
    return true;
}
- (bool)needsExtendedHelper {
    for (unsigned i = 0; i < IW_TEXTURE_SLOTS; ++i) if (vertexTextures[i]) return true;
    for (unsigned i = 0; i < IW_SAMPLER_SLOTS; ++i) if (vertexSamplers[i]) return true;
    return ext.indexKind || ext.instances != 1 || ext.firstInstance || ext.fill;
}
/* 0x8703 drawBody for a metal-087-v1 helper. Bindings use the (kind,slot,n,payload)
 * encoding with resident image handles (kinds 3/6) and 0x8702 PSO handle. */
- (bool)appendExtendedTo:(IWBytes *)packet retaining:(NSMutableArray *)samples {
    uint32_t pso087 = [pipeline ensureHandle087];
    if (!pso087) return false;
    IWBytes bindings = {0};
    bool ok = true;
    uint32_t count = 0;
    if (hasBlendColor) {
        IWBinding b = {IW_BLEND_COLOR, 0, sizeof(blendColor)};
        ok = iw_append(&bindings, &b, sizeof(b)) && iw_append(&bindings, blendColor, sizeof(blendColor));
        if (ok) ++count;
    }
    for (unsigned i = 0; ok && i < IW_TEXTURE_SLOTS; ++i) {
        if (!textures[i]) continue;
        uint32_t handle = [textures[i] ensureResidentWithLoad:true retaining:samples];
        IWBinding b = {IW_FRAGMENT_TEXTURE, i, sizeof(handle)};
        ok = handle && iw_append(&bindings, &b, sizeof(b)) && iw_append(&bindings, &handle, sizeof(handle));
        if (ok) ++count;
    }
    for (unsigned i = 0; ok && i < IW_SAMPLER_SLOTS; ++i) {
        if (!samplers[i]) continue;
        uint32_t handle = samplers[i].handle;
        IWBinding b = {IW_FRAGMENT_SAMPLER, i, sizeof(handle)};
        ok = handle && iw_append(&bindings, &b, sizeof(b)) && iw_append(&bindings, &handle, sizeof(handle));
        if (ok) ++count;
    }
    for (unsigned i = 0; ok && i < IW_TEXTURE_SLOTS; ++i) {
        if (!vertexTextures[i]) continue;
        uint32_t handle = [vertexTextures[i] ensureResidentWithLoad:true retaining:samples];
        IWBinding b = {IW087_VERTEX_TEXTURE, i, sizeof(handle)};
        ok = handle && iw_append(&bindings, &b, sizeof(b)) && iw_append(&bindings, &handle, sizeof(handle));
        if (ok) ++count;
    }
    for (unsigned i = 0; ok && i < IW_SAMPLER_SLOTS; ++i) {
        if (!vertexSamplers[i]) continue;
        uint32_t handle = vertexSamplers[i].handle;
        IWBinding b = {IW087_VERTEX_SAMPLER, i, sizeof(handle)};
        ok = handle && iw_append(&bindings, &b, sizeof(b)) && iw_append(&bindings, &handle, sizeof(handle));
        if (ok) ++count;
    }
    for (unsigned s = 0; ok && s < 2; ++s)
        for (unsigned i = 0; ok && i < IW_SLOTS; ++i) {
            id r = resources[s][i];
            if (!r) continue;
            size_t n;
            const uint8_t *p;
            bool stream = s == 0 && (pipeline->_vertexStreams & (1u << i));
            uint32_t offset = (uint32_t)offsets[s][i];
            if ([r isKindOfClass:[IOSwineMetalBuffer class]]) {
                IOSwineMetalBuffer *buf = r;
                size_t skip = stream ? 0 : offset;
                n = buf.length - skip;
                p = (uint8_t *)buf.contents + skip;
            } else {
                NSData *data = r;
                n = data.length;
                p = data.bytes;
            }
            IWBinding b = {stream ? IW087_VERTEX_STREAM : s + 1, i, (uint32_t)n + (stream ? 4u : 0u)};
            ok = iw_append(&bindings, &b, sizeof(b)) && (!stream || iw_append(&bindings, &offset, sizeof(offset))) &&
                 iw_append(&bindings, p, n);
            if (ok) ++count;
        }
    IW087Draw d = ext;
    d.pso = pso087;
    size_t start = packet->size;
    uint32_t placeholder = 0;
    ok = ok && iw_append(packet, &placeholder, sizeof(placeholder)) &&
         iw087_append_draw(&packet->data, &packet->size, &packet->capacity, &d, indices.bytes, indices.length,
                           count, bindings.data, bindings.size);
    if (ok) {
        uint32_t bytes = (uint32_t)(packet->size - start - sizeof(placeholder));
        __builtin_memcpy(packet->data + start, &bytes, sizeof(bytes));
    }
    iw_free(&bindings);
    return ok;
}
@end
typedef struct {
    IW087ColorSlot s[IW087_MAX_COLORS];
} IWColorSlots;
typedef struct {
    __unsafe_unretained IOSwineMetalTexture *t[IW087_MAX_COLORS], *r[IW087_MAX_COLORS];
} IWColorTextures;
@interface IOSwineMetalRenderEncoder : IOSwineMetalEncoder {
    IOSwineMetalTexture *_texture, *_resolve, *_depthTexture, *_stencilTexture;
    IOSwineMetalDraw *_state;
    NSMutableArray *_draws;
    IOSwineMetalDepthStencilState *_depthStencilState;
    uint32_t _stencilFrontRef, _stencilBackRef, _cull, _winding, _fill;
  @public
    NSUInteger _passSamples;
    IWPass _pass;
    IW087Pass _pass087;
    /* Color slots 1..7 of a metal-mrt-v1 pass; slot 0 stays in _texture/_resolve/_pass087. */
    IOSwineMetalTexture *_extraTextures[IW087_MAX_COLORS], *_extraResolves[IW087_MAX_COLORS];
    IWColorSlots _slots;
    uint32_t _colorCount;
}
- (void)configure:(IOSwineMetalTexture *)texture color:(MTLRenderPassColorAttachmentDescriptor *)color;
- (void)configureSlot:(NSUInteger)i texture:(IOSwineMetalTexture *)texture resolve:(IOSwineMetalTexture *)resolve
                color:(MTLRenderPassColorAttachmentDescriptor *)color store:(NSUInteger)store;
- (void)configureResolve:(IOSwineMetalTexture *)resolve color:(MTLRenderPassColorAttachmentDescriptor *)color
                   depth:(MTLRenderPassDepthAttachmentDescriptor *)depth
                 stencil:(MTLRenderPassStencilAttachmentDescriptor *)stencil;
- (void)setStoreForResolve;
@end
@implementation IOSwineMetalRenderEncoder
+ (void)initialize { adopt(self, "MTLRenderCommandEncoder"); }
- (void)configure:(IOSwineMetalTexture *)texture color:(MTLRenderPassColorAttachmentDescriptor *)color {
    IWColor c = color.clearColor;
    _texture = texture;
    uint32_t w = (uint32_t)mipDimension(texture.width, color.level);
    uint32_t h = (uint32_t)mipDimension(texture.height, color.level);
    NSUInteger cStore = color.storeAction == 4 ? (color.resolveTexture ? 2 : (texture.storageMode == 3 ? 0 : Store))
                                               : color.storeAction;
    _pass = (IWPass){w, h, (uint32_t)color.loadAction, (uint32_t)cStore,
                     {c.red, c.green, c.blue, c.alpha}};
    _pass087 = (IW087Pass){.width = w, .height = h,
                           .color = {0, (uint32_t)color.level, (uint32_t)color.slice}};
    _pass087.cLoad = (uint32_t)color.loadAction;
    _pass087.cStore = (uint32_t)cStore;
    __builtin_memcpy(_pass087.clear, _pass.clear, sizeof(_pass087.clear));
    _pass087.clearDepth = 1.0;
    _state = [IOSwineMetalDraw new];
    _draws = [NSMutableArray new];
    [self setViewport:(IWViewport){0, 0, w, h, 0, 1}];
    [self setScissorRect:(IWScissor){0, 0, w, h}];
}
- (void)configureResolve:(IOSwineMetalTexture *)resolve color:(MTLRenderPassColorAttachmentDescriptor *)color
                   depth:(MTLRenderPassDepthAttachmentDescriptor *)depth
                 stencil:(MTLRenderPassStencilAttachmentDescriptor *)stencil {
    _resolve = resolve;
    if (_resolve) {
        _pass087.resolve.level = (uint32_t)color.resolveLevel;
        _pass087.resolve.layer = (uint32_t)color.resolveSlice;
    }
    _depthTexture = depth.texture;
    _stencilTexture = stencil.texture;
    if (_depthTexture) {
        _pass087.depth.level = (uint32_t)depth.level;
        _pass087.depth.layer = (uint32_t)depth.slice;
        _pass087.dLoad = (uint32_t)depth.loadAction;
        _pass087.dStore =
            (uint32_t)(depth.storeAction == 4 ? (_depthTexture.storageMode == 3 ? 0 : Store) : depth.storeAction);
        _pass087.clearDepth = depth.clearDepth;
    }
    if (_stencilTexture) {
        _pass087.stencil.level = (uint32_t)stencil.level;
        _pass087.stencil.layer = (uint32_t)stencil.slice;
        _pass087.sLoad = (uint32_t)stencil.loadAction;
        _pass087.sStore = (uint32_t)(stencil.storeAction == 4 ? (_stencilTexture.storageMode == 3 ? 0 : Store)
                                                              : stencil.storeAction);
        _pass087.clearStencil = stencil.clearStencil & 0xff;
    }
}
- (void)setStoreForResolve { _pass.store = Store; }
- (void)configureSlot:(NSUInteger)i texture:(IOSwineMetalTexture *)texture resolve:(IOSwineMetalTexture *)resolve
                color:(MTLRenderPassColorAttachmentDescriptor *)color store:(NSUInteger)store {
    if (!i || i >= IW087_MAX_COLORS) return;
    IWColor c = color.clearColor;
    _extraTextures[i] = texture;
    _extraResolves[i] = resolve;
    _slots.s[i] = (IW087ColorSlot){.color = {0, (uint32_t)color.level, (uint32_t)color.slice},
                                   .resolve = {0, resolve ? (uint32_t)color.resolveLevel : 0,
                                               resolve ? (uint32_t)color.resolveSlice : 0},
                                   .load = (uint32_t)color.loadAction,
                                   .store = (uint32_t)store,
                                   .clear = {(float)c.red, (float)c.green, (float)c.blue, (float)c.alpha}};
    if (_colorCount < i + 1) _colorCount = (uint32_t)i + 1;
}
- (void)setCullMode:(NSUInteger)mode {
    if (!_state || mode > 2) { [self.command recordError:@"Invalid cull mode."]; return; }
    _cull = (uint32_t)mode;
}
- (void)setFrontFacingWinding:(NSUInteger)winding {
    if (!_state || winding > 1) { [self.command recordError:@"Invalid front-facing winding."]; return; }
    _winding = (uint32_t)winding;
}
- (void)setTriangleFillMode:(NSUInteger)mode {
    if (!_state || mode > 1) { [self.command recordError:@"Invalid triangle fill mode."]; return; }
    _fill = (uint32_t)mode;
}
- (void)setDepthBias:(float)bias slopeScale:(float)slope clamp:(float)clamp { (void)bias; (void)slope; (void)clamp; }
- (void)setDepthClipMode:(NSUInteger)mode { (void)mode; }
- (void)setScissorRects:(const IWScissor *)rects count:(NSUInteger)count {
    if (count != 1 || !rects) { [self.command recordError:@"Only one scissor rectangle is supported."]; return; }
    [self setScissorRect:rects[0]];
}
- (void)setViewports:(const IWViewport *)viewports count:(NSUInteger)count {
    if (count != 1 || !viewports) { [self.command recordError:@"Only one viewport is supported."]; return; }
    [self setViewport:viewports[0]];
}
- (void)updateFence:(id)fence afterStages:(NSUInteger)stages { (void)fence; (void)stages; }
- (void)waitForFence:(id)fence beforeStages:(NSUInteger)stages { (void)fence; (void)stages; }
- (void)memoryBarrierWithScope:(NSUInteger)scope afterStages:(NSUInteger)after beforeStages:(NSUInteger)before {
    (void)scope; (void)after; (void)before;
}
- (void)memoryBarrierWithResources:(const id __unsafe_unretained *)resources count:(NSUInteger)count
                       afterStages:(NSUInteger)after beforeStages:(NSUInteger)before {
    (void)resources; (void)count; (void)after; (void)before;
}
- (void)useResource:(id)resource usage:(NSUInteger)usage { (void)resource; (void)usage; }
- (void)useResource:(id)resource usage:(NSUInteger)usage stages:(NSUInteger)stages {
    (void)resource; (void)usage; (void)stages;
}
- (void)useResources:(const id __unsafe_unretained *)resources count:(NSUInteger)count usage:(NSUInteger)usage {
    (void)resources; (void)count; (void)usage;
}
- (void)useResources:(const id __unsafe_unretained *)resources count:(NSUInteger)count usage:(NSUInteger)usage
              stages:(NSUInteger)stages {
    (void)resources; (void)count; (void)usage; (void)stages;
}
- (void)useHeap:(id)heap { (void)heap; }
- (void)useHeap:(id)heap stages:(NSUInteger)stages { (void)heap; (void)stages; }
- (void)useHeaps:(const id __unsafe_unretained *)heaps count:(NSUInteger)count { (void)heaps; (void)count; }
- (void)useHeaps:(const id __unsafe_unretained *)heaps count:(NSUInteger)count stages:(NSUInteger)stages {
    (void)heaps; (void)count; (void)stages;
}
- (void)setVisibilityResultMode:(NSUInteger)mode offset:(NSUInteger)offset { (void)mode; (void)offset; }
- (void)setColorStoreAction:(NSUInteger)storeAction atIndex:(NSUInteger)colorAttachmentIndex {
    if (_state && colorAttachmentIndex && colorAttachmentIndex < _colorCount &&
        _extraTextures[colorAttachmentIndex] && storeAction <= 3) {
        NSUInteger i = colorAttachmentIndex;
        if ((storeAction == 2 || storeAction == 3) != (_extraResolves[i] != nil) ||
            (_extraTextures[i].storageMode == 3 && (storeAction & 1u))) {
            [self.command recordError:@"Invalid deferred color store action."];
            return;
        }
        _slots.s[i].store = (uint32_t)storeAction;
        return;
    }
    if (!_state || colorAttachmentIndex != 0 || storeAction > 3) return;
    if ((storeAction == 2 || storeAction == 3) && !_resolve) {
        [self.command recordError:@"Resolve store action without a resolve texture."];
        return;
    }
    if (_texture.storageMode == 3 && (storeAction & 1u)) {
        [self.command recordError:@"Memoryless color attachment cannot store."];
        return;
    }
    _pass.store = (uint32_t)storeAction;
    _pass087.cStore = (uint32_t)storeAction;
}
- (void)setColorStoreActionOptions:(NSUInteger)options atIndex:(NSUInteger)colorAttachmentIndex {
    (void)options; (void)colorAttachmentIndex;
}
- (void)setDepthStoreAction:(NSUInteger)storeAction {
    if (!_state || !_depthTexture || storeAction > Store) return;
    if (_depthTexture.storageMode == 3 && (storeAction & 1u)) {
        [self.command recordError:@"Memoryless depth attachment cannot store."];
        return;
    }
    _pass087.dStore = (uint32_t)storeAction;
}
- (void)setDepthStoreActionOptions:(NSUInteger)options { (void)options; }
- (void)setStencilStoreAction:(NSUInteger)storeAction {
    if (!_state || !_stencilTexture || storeAction > Store) return;
    if (_stencilTexture.storageMode == 3 && (storeAction & 1u)) {
        [self.command recordError:@"Memoryless stencil attachment cannot store."];
        return;
    }
    _pass087.sStore = (uint32_t)storeAction;
}
- (void)setStencilStoreActionOptions:(NSUInteger)options { (void)options; }
- (void)textureBarrier {}
- (void)setRenderPipelineState:(IOSwineMetalPipeline *)state {
    if (!_state || ![state isKindOfClass:[IOSwineMetalPipeline class]] || state.device != _texture.device) {
        [self.command recordError:@"Invalid render pipeline state."];
        return;
    }
    NSUInteger passDepth = _depthTexture ? _depthTexture.pixelFormat : 0;
    NSUInteger passStencil = _stencilTexture ? _stencilTexture.pixelFormat : 0;
    bool mismatch = state->_colorFormat != _texture.pixelFormat || state->_sampleCount != _passSamples;
    /* Extra slots must agree where both sides have one; unmatched slots are discarded/preserved. */
    for (uint32_t i = 1; i < _colorCount; ++i)
        mismatch = mismatch || (state->_extraColors[i] && _extraTextures[i] &&
                                state->_extraColors[i] != _extraTextures[i].pixelFormat);
    if (_texture.device.hasExtended087) {
        mismatch = mismatch || state->_depthFormat != passDepth || state->_stencilFormat != passStencil;
    } else {
        mismatch = mismatch || (state->_depthFormat && state->_depthFormat != passDepth) ||
                   (state->_stencilFormat && state->_stencilFormat != passStencil);
    }
    if (mismatch) {
        [self.command recordError:@"Render pipeline attachment formats or sample count do not match the pass."];
        return;
    }
    _state->pipeline = state;
}
- (void)setViewport:(IWViewport)v {
    if (!_state) {
        [self.command recordError:@"Viewport requires the Vulkan helper."];
        return;
    }
    float values[] = {v.x, v.y, v.width, v.height, v.near, v.far};
    __builtin_memcpy(_state->draw.viewport, values, sizeof(values));
}
- (void)setScissorRect:(IWScissor)r {
    NSUInteger w = _pass087.width ?: _texture.width, h = _pass087.height ?: _texture.height;
    if (!_state || r.x > w || r.y > h || r.width > w - r.x || r.height > h - r.y) {
        [self.command recordError:@"Scissor exceeds the render attachment."];
        return;
    }
    uint32_t values[] = {r.x, r.y, r.width, r.height};
    __builtin_memcpy(_state->draw.scissor, values, sizeof(values));
}
- (void)bindBytes:(const void *)p length:(NSUInteger)n stage:(unsigned)s index:(NSUInteger)i {
    if (!_state || !p || !n || n > 4096 || i >= IW_SLOTS) {
        [self.command recordError:@"Invalid inline buffer binding."];
        return;
    }
    _state->resources[s][i] = [NSData dataWithBytes:p length:n];
    _state->offsets[s][i] = 0;
}
- (void)setVertexBytes:(const void *)p length:(NSUInteger)n atIndex:(NSUInteger)i {
    [self bindBytes:p length:n stage:0 index:i];
}
- (void)setFragmentBytes:(const void *)p length:(NSUInteger)n atIndex:(NSUInteger)i {
    [self bindBytes:p length:n stage:1 index:i];
}
- (void)bindBuffer:(IOSwineMetalBuffer *)buf offset:(NSUInteger)off stage:(unsigned)s index:(NSUInteger)i {
    if (!_state || i >= IW_SLOTS ||
        (buf && (![buf isKindOfClass:[IOSwineMetalBuffer class]] || buf.device != _texture.device ||
                 off >= buf.length))) {
        [self.command recordError:@"Invalid shared buffer binding."];
        return;
    }
    _state->resources[s][i] = buf;
    _state->offsets[s][i] = off;
}
- (void)setVertexBuffer:(IOSwineMetalBuffer *)buf offset:(NSUInteger)off atIndex:(NSUInteger)i {
    [self bindBuffer:buf offset:off stage:0 index:i];
}
- (void)setFragmentBuffer:(IOSwineMetalBuffer *)buf offset:(NSUInteger)off atIndex:(NSUInteger)i {
    [self bindBuffer:buf offset:off stage:1 index:i];
}
- (void)setBufferOffset:(NSUInteger)off stage:(unsigned)s index:(NSUInteger)i {
    if (!_state || i >= IW_SLOTS) {
        [self.command recordError:@"Invalid buffer offset index."];
        return;
    }
    id r = _state->resources[s][i];
    if (![r isKindOfClass:[IOSwineMetalBuffer class]] || off >= [(IOSwineMetalBuffer *)r length]) {
        [self.command recordError:@"Invalid buffer offset."];
        return;
    }
    _state->offsets[s][i] = off;
}
- (void)setVertexBufferOffset:(NSUInteger)off atIndex:(NSUInteger)i {
    [self setBufferOffset:off stage:0 index:i];
}
- (void)setFragmentBufferOffset:(NSUInteger)off atIndex:(NSUInteger)i {
    [self setBufferOffset:off stage:1 index:i];
}
- (void)bindBuffers:(IOSwineMetalBuffer *const __unsafe_unretained *)buffers offsets:(const NSUInteger *)offsets
              range:(IWRange)range stage:(unsigned)stage {
    if (range.location > IW_SLOTS || range.length > IW_SLOTS - range.location || (range.length && (!buffers || !offsets))) {
        [self.command recordError:@"Invalid buffer binding range."]; return;
    }
    for (NSUInteger i = 0; i < range.length; ++i)
        [self bindBuffer:buffers[i] offset:offsets[i] stage:stage index:range.location + i];
}
- (void)setVertexBuffers:(IOSwineMetalBuffer *const __unsafe_unretained *)buffers offsets:(const NSUInteger *)offsets withRange:(IWRange)range {
    [self bindBuffers:buffers offsets:offsets range:range stage:0];
}
- (void)setFragmentBuffers:(IOSwineMetalBuffer *const __unsafe_unretained *)buffers offsets:(const NSUInteger *)offsets withRange:(IWRange)range {
    [self bindBuffers:buffers offsets:offsets range:range stage:1];
}
- (void)setFragmentTexture:(IOSwineMetalTexture *)tex atIndex:(NSUInteger)i {
    if (!_state || i >= IW_TEXTURE_SLOTS || ![self validTexture:tex]) {
        [self.command recordError:@"Invalid fragment texture binding."]; return;
    }
    _state->textures[i] = tex;
}
- (bool)validTexture:(IOSwineMetalTexture *)tex {
    return !tex || ([tex isKindOfClass:[IOSwineMetalTexture class]] && tex.device == _texture.device &&
                    !tex.framebufferOnly && tex != _texture && tex != _resolve && (!tex.usage || (tex.usage & 1)));
}
- (void)setVertexTexture:(IOSwineMetalTexture *)tex atIndex:(NSUInteger)i {
    if (!_state || i >= IW_TEXTURE_SLOTS || ![self validTexture:tex]) {
        [self.command recordError:@"Invalid vertex texture binding."]; return;
    }
    _state->vertexTextures[i] = tex;
}
- (void)setVertexSamplerState:(IOSwineMetalSampler *)sampler atIndex:(NSUInteger)i {
    if (!_state || i >= IW_SAMPLER_SLOTS || (sampler && (![sampler isKindOfClass:[IOSwineMetalSampler class]] || sampler.device != _texture.device))) {
        [self.command recordError:@"Invalid vertex sampler binding."]; return;
    }
    _state->vertexSamplers[i] = sampler;
}
- (void)setVertexSamplerState:(IOSwineMetalSampler *)sampler lodMinClamp:(float)lodMin lodMaxClamp:(float)lodMax
                      atIndex:(NSUInteger)i {
    (void)lodMin; (void)lodMax;
    [self setVertexSamplerState:sampler atIndex:i];
}
- (void)setFragmentSamplerState:(IOSwineMetalSampler *)sampler lodMinClamp:(float)lodMin lodMaxClamp:(float)lodMax
                        atIndex:(NSUInteger)i {
    (void)lodMin; (void)lodMax;
    [self setFragmentSamplerState:sampler atIndex:i];
}
static bool validRange(IWRange r, NSUInteger slots, const void *items) {
    return r.location <= slots && r.length <= slots - r.location && (!r.length || items);
}
- (void)setVertexTextures:(IOSwineMetalTexture *const __unsafe_unretained *)textures withRange:(IWRange)range {
    if (!validRange(range, IW_TEXTURE_SLOTS, textures)) { [self.command recordError:@"Invalid texture range."]; return; }
    for (NSUInteger i = 0; i < range.length; ++i) [self setVertexTexture:textures[i] atIndex:range.location + i];
}
- (void)setFragmentTextures:(IOSwineMetalTexture *const __unsafe_unretained *)textures withRange:(IWRange)range {
    if (!validRange(range, IW_TEXTURE_SLOTS, textures)) { [self.command recordError:@"Invalid texture range."]; return; }
    for (NSUInteger i = 0; i < range.length; ++i) [self setFragmentTexture:textures[i] atIndex:range.location + i];
}
- (void)setVertexSamplerStates:(IOSwineMetalSampler *const __unsafe_unretained *)samplers withRange:(IWRange)range {
    if (!validRange(range, IW_SAMPLER_SLOTS, samplers)) { [self.command recordError:@"Invalid sampler range."]; return; }
    for (NSUInteger i = 0; i < range.length; ++i) [self setVertexSamplerState:samplers[i] atIndex:range.location + i];
}
- (void)setFragmentSamplerStates:(IOSwineMetalSampler *const __unsafe_unretained *)samplers withRange:(IWRange)range {
    if (!validRange(range, IW_SAMPLER_SLOTS, samplers)) { [self.command recordError:@"Invalid sampler range."]; return; }
    for (NSUInteger i = 0; i < range.length; ++i) [self setFragmentSamplerState:samplers[i] atIndex:range.location + i];
}
- (void)setFragmentSamplerState:(IOSwineMetalSampler *)sampler atIndex:(NSUInteger)i {
    if (!_state || i >= IW_SAMPLER_SLOTS || (sampler && (![sampler isKindOfClass:[IOSwineMetalSampler class]] || sampler.device != _texture.device))) {
        [self.command recordError:@"Invalid fragment sampler binding."]; return;
    }
    _state->samplers[i] = sampler;
}
- (void)setBlendColorRed:(float)r green:(float)g blue:(float)b alpha:(float)a {
    if (!_state) { [self.command recordError:@"No render state for blend constants."]; return; }
    float values[] = {r,g,b,a};
    __builtin_memcpy(_state->blendColor,values,sizeof(values));
    _state->hasBlendColor = true;
}
- (void)setDepthStencilState:(IOSwineMetalDepthStencilState *)state {
    if (!self.command || !_state) return;
    if (state && (![state isKindOfClass:[IOSwineMetalDepthStencilState class]] || state.device != _texture.device)) {
        [self.command recordError:@"Invalid depth/stencil state."];
        return;
    }
    _depthStencilState = state;
}
- (void)setStencilReferenceValue:(uint32_t)value {
    if (!self.command) return;
    _stencilFrontRef = _stencilBackRef = value;
}
- (void)setStencilFrontReferenceValue:(uint32_t)front backReferenceValue:(uint32_t)back {
    if (!self.command) return;
    _stencilFrontRef = front;
    _stencilBackRef = back;
}
/* One snapshot for every draw overload; raster, depth/stencil and both
 * stencil references are captured here, not at endEncoding. */
- (void)snapshot:(NSUInteger)type start:(NSUInteger)start count:(NSUInteger)count instances:(NSUInteger)instances
    baseInstance:(NSUInteger)baseInstance indexType:(NSUInteger)indexType indexBuffer:(id)indexBuffer
          offset:(NSUInteger)offset baseVertex:(long)baseVertex {
    if (!count || !instances) return;
    if (!_state || !_state->pipeline || type > 4 || start > UINT32_MAX || count > UINT32_MAX - start ||
        instances > UINT32_MAX || baseInstance > UINT32_MAX || baseVertex < INT32_MIN || baseVertex > INT32_MAX) {
        [self.command recordError:@"Unsupported primitive or missing render pipeline."];
        return;
    }
    IOSwineMetalDraw *snapshot = [IOSwineMetalDraw new];
    snapshot->draw = _state->draw;
    snapshot->pipeline = _state->pipeline;
    snapshot->draw.primitive = (uint32_t)type;
    snapshot->draw.start = (uint32_t)start;
    snapshot->draw.count = (uint32_t)count;
    IW087Draw *e = &snapshot->ext;
    *e = (IW087Draw){.primitive = (uint32_t)type, .start = (uint32_t)start, .count = (uint32_t)count,
                     .instances = (uint32_t)instances, .firstInstance = (uint32_t)baseInstance,
                     .baseVertex = (int32_t)baseVertex};
    __builtin_memcpy(e->scissor, _state->draw.scissor, sizeof(e->scissor));
    __builtin_memcpy(e->viewport, _state->draw.viewport, sizeof(e->viewport));
    e->cull = _cull;
    e->winding = _winding;
    e->fill = _fill;
    e->frontRef = _stencilFrontRef & 0xff;
    e->backRef = _stencilBackRef & 0xff;
    e->ds = _depthStencilState ? _depthStencilState->_state : iw087_default_depth_stencil();
    if (indexBuffer) {
        IOSwineMetalBuffer *buf = indexBuffer;
        size_t size = indexType == 0 ? 2 : 4;
        e->indexKind = iw087_index_kind(indexType);
        e->start = 0;
        if (![buf isKindOfClass:[IOSwineMetalBuffer class]] || buf.device != _texture.device || !e->indexKind ||
            offset % size || offset > buf.length || count > (buf.length - offset) / size) {
            [self.command recordError:@"Invalid index buffer, type, alignment or range."];
            return;
        }
        snapshot->indices = [NSData dataWithBytes:(const uint8_t *)buf.contents + offset length:count * size];
    } else if (baseVertex) {
        [self.command recordError:@"Non-indexed draws cannot have a base vertex."];
        return;
    }
    for (unsigned s = 0; s < 2; ++s)
        for (unsigned i = 0; i < IW_SLOTS; ++i)
            snapshot->resources[s][i] = _state->resources[s][i];
    __builtin_memcpy(snapshot->offsets, _state->offsets, sizeof(snapshot->offsets));
    for (unsigned i = 0; i < IW_TEXTURE_SLOTS; ++i) snapshot->textures[i] = _state->textures[i];
    for (unsigned i = 0; i < IW_SAMPLER_SLOTS; ++i) snapshot->samplers[i] = _state->samplers[i];
    for (unsigned i = 0; i < IW_TEXTURE_SLOTS; ++i) snapshot->vertexTextures[i] = _state->vertexTextures[i];
    for (unsigned i = 0; i < IW_SAMPLER_SLOTS; ++i) snapshot->vertexSamplers[i] = _state->vertexSamplers[i];
    __builtin_memcpy(snapshot->blendColor,_state->blendColor,sizeof(snapshot->blendColor));
    snapshot->hasBlendColor = _state->hasBlendColor;
    /* Legacy helpers only support non-indexed, single-instance draws with
     * fragment-only resources and non-point primitives. */
    if (!_texture.device.hasExtended087) {
        if ([snapshot needsExtendedHelper]) {
            [self.command recordError:e->indexKind ? @"Indexed draws require a metal-087-v1 helper."
                                      : e->instances != 1 || e->firstInstance ? @"Instanced draws require a metal-087-v1 helper."
                                      : e->fill ? @"Line fill mode requires a metal-087-v1 helper."
                                                : @"Vertex-stage textures/samplers require a metal-087-v1 helper."];
            return;
        }
        if (type < 1) {
            [self.command recordError:@"Point primitives require a metal-087-v1 helper."];
            return;
        }
    } else if (e->fill && !(_texture.device->_caps.flags & IW087_CAP_LINE_FILL)) {
        [self.command recordError:@"Line fill mode is unsupported by this Vulkan device."];
        return;
    }
    [_draws addObject:snapshot];
}
- (void)drawPrimitives:(NSUInteger)type vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count {
    [self snapshot:type start:start count:count instances:1 baseInstance:0 indexType:0 indexBuffer:nil offset:0
        baseVertex:0];
}
- (void)drawPrimitives:(NSUInteger)type vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count
         instanceCount:(NSUInteger)instanceCount {
    [self snapshot:type start:start count:count instances:instanceCount baseInstance:0 indexType:0 indexBuffer:nil
            offset:0 baseVertex:0];
}
- (void)drawPrimitives:(NSUInteger)type vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count
         instanceCount:(NSUInteger)instanceCount baseInstance:(NSUInteger)baseInstance {
    [self snapshot:type start:start count:count instances:instanceCount baseInstance:baseInstance indexType:0
       indexBuffer:nil offset:0 baseVertex:0];
}
- (void)drawIndexedPrimitives:(NSUInteger)primitiveType indexCount:(NSUInteger)indexCount
                    indexType:(NSUInteger)indexType indexBuffer:(id)indexBuffer
            indexBufferOffset:(NSUInteger)indexBufferOffset instanceCount:(NSUInteger)instanceCount
                   baseVertex:(long)baseVertex baseInstance:(NSUInteger)baseInstance {
    if (!indexBuffer) { [self.command recordError:@"Indexed draw without an index buffer."]; return; }
    [self snapshot:primitiveType start:0 count:indexCount instances:instanceCount baseInstance:baseInstance
         indexType:indexType indexBuffer:indexBuffer offset:indexBufferOffset baseVertex:baseVertex];
}
- (void)drawIndexedPrimitives:(NSUInteger)primitiveType indexCount:(NSUInteger)indexCount
                    indexType:(NSUInteger)indexType indexBuffer:(id)indexBuffer
            indexBufferOffset:(NSUInteger)indexBufferOffset instanceCount:(NSUInteger)instanceCount {
    [self drawIndexedPrimitives:primitiveType indexCount:indexCount indexType:indexType indexBuffer:indexBuffer
              indexBufferOffset:indexBufferOffset instanceCount:instanceCount baseVertex:0 baseInstance:0];
}
- (void)drawIndexedPrimitives:(NSUInteger)primitiveType indexCount:(NSUInteger)indexCount
                    indexType:(NSUInteger)indexType indexBuffer:(id)indexBuffer
            indexBufferOffset:(NSUInteger)indexBufferOffset {
    [self drawIndexedPrimitives:primitiveType indexCount:indexCount indexType:indexType
                    indexBuffer:indexBuffer indexBufferOffset:indexBufferOffset instanceCount:1];
}
- (void)endEncoding {
    if (_texture) {
        IOSwineMetalTexture *texture = _texture, *resolve = _resolve;
        IOSwineMetalTexture *depthTexture = _depthTexture, *stencilTexture = _stencilTexture;
        NSUInteger passSamples = _passSamples;
        IWPass pass = _pass;
        IW087Pass pass087 = _pass087;
        NSMutableArray *draws = _draws;
        bool rgba = texture.pixelFormat == IW_RGBA8Unorm;
        uint32_t colorCount = _colorCount > 1 ? _colorCount : 1;
        IWColorSlots slots = _slots;
        /* Blocks cannot capture object arrays: copy unretained pointers, keep them alive via an array. */
        IWColorTextures extra = {0};
        NSMutableArray *extraKeep = [NSMutableArray new];
        for (uint32_t i = 1; i < colorCount; ++i) {
            if (!_extraTextures[i]) continue;
            extra.t[i] = _extraTextures[i];
            extra.r[i] = _extraResolves[i];
            [extraKeep addObject:_extraTextures[i]];
            if (_extraResolves[i]) [extraKeep addObject:_extraResolves[i]];
            if (slots.s[i].store & 1u) [self.command markIOSurfaceWrite:_extraTextures[i]];
            if (_extraResolves[i]) [self.command markIOSurfaceWrite:_extraResolves[i]];
        }
        // Avoid a command -> operations -> command retain cycle when an app abandons an encoder.
        __unsafe_unretained IOSwineMetalCommandBuffer *command = self.command;
        if (pass087.cStore & 1u) [self.command markIOSurfaceWrite:texture];
        if (resolve) [self.command markIOSurfaceWrite:resolve];
        [self.command record:^bool {
          IOSwineMetalDevice *device = texture.device;
          bool use087 = false;
          if (device.hasExtended087) {
              if (colorCount > 1 || texture.pixelFormat != BGRA8Unorm || resolve != nil || passSamples != 1 ||
                  depthTexture != nil || stencilTexture != nil ||
                  pass087.color.level != 0 || pass087.color.layer != 0 ||
                  texture.textureType != Texture2D || [texture hasResident]) {
                  use087 = true;
              }
              for (NSUInteger i = 0; !use087 && i < draws.count; ++i) {
                  IOSwineMetalDraw *d = draws[i];
                  if ([d needsExtendedHelper] || d->ext.primitive == 0 ||
                      d->ext.cull != 0 || d->ext.winding != 0 ||
                      (d->pipeline->_handle087 != 0 && d->pipeline.handle == 0)) {
                      use087 = true;
                      break;
                  }
                  for (unsigned t = 0; t < IW_TEXTURE_SLOTS; ++t) {
                      IOSwineMetalTexture *tex = d->textures[t];
                      if (tex && ([tex hasResident] || tex.mipmapLevelCount > 1 || tex.arrayLength > 1 ||
                                  tex.textureType != Texture2D ||
                                  (tex.pixelFormat != BGRA8Unorm && tex.pixelFormat != IW_RGBA8Unorm))) {
                          use087 = true;
                          break;
                      }
                  }
              }
          }
          IWBytes packet = {0};
          bool ok = true;
          __attribute__((objc_precise_lifetime)) NSMutableArray *samples = [NSMutableArray new];
          if (use087) {
              const char *failStep = NULL;
              IW087Pass p = pass087;
              p.drawCount = (uint32_t)draws.count;
              p.color.image = [texture ensureResidentWithLoad:(p.cLoad == 1) retaining:samples];
              ok = p.color.image != 0;
              if (!ok) failStep = "color-resident";
              if (ok && resolve) {
                  p.resolve.image = [resolve ensureResidentWithLoad:false retaining:samples];
                  ok = p.resolve.image != 0;
                  if (!ok) failStep = "resolve-resident";
              }
              if (ok && depthTexture) {
                  p.depth.image = [depthTexture ensureResidentWithLoad:false retaining:samples];
                  ok = p.depth.image != 0;
                  if (!ok) failStep = "depth-resident";
              }
              if (ok && stencilTexture) {
                  p.stencil.image = (stencilTexture == depthTexture)
                                        ? p.depth.image
                                        : [stencilTexture ensureResidentWithLoad:false retaining:samples];
                  ok = p.stencil.image != 0;
                  if (!ok) failStep = "stencil-resident";
              }
              IWColorSlots s = slots;
              (void)extraKeep;
              for (uint32_t i = 1; ok && i < colorCount; ++i) {
                  if (!extra.t[i]) {
                      s.s[i] = (IW087ColorSlot){0};
                      continue;
                  }
                  IOSwineMetalTexture *t = extra.t[i], *r = extra.r[i];
                  s.s[i].color.image = [t ensureResidentWithLoad:(s.s[i].load == 1) retaining:samples];
                  ok = s.s[i].color.image != 0;
                  if (ok && r) {
                      s.s[i].resolve.image = [r ensureResidentWithLoad:false retaining:samples];
                      ok = s.s[i].resolve.image != 0;
                  }
                  if (!ok) failStep = "extra-color-resident";
              }
              if (ok && colorCount > 1) {
                  s.s[0] = (IW087ColorSlot){.color = p.color, .resolve = p.resolve, .load = p.cLoad,
                                            .store = p.cStore};
                  __builtin_memcpy(s.s[0].clear, p.clear, sizeof(p.clear));
                  ok = iw087_append_mrt_pass_header(&packet.data, &packet.size, &packet.capacity, &p, colorCount,
                                                    s.s);
                  if (!ok) failStep = "mrt-pass-header";
              } else if (ok) {
                  ok = iw087_append_pass_header(&packet.data, &packet.size, &packet.capacity, &p);
                  if (!ok) failStep = "pass-header";
              }
              for (NSUInteger i = 0; ok && i < draws.count; ++i) {
                  ok = [(IOSwineMetalDraw *)draws[i] appendExtendedTo:&packet retaining:samples];
                  if (!ok) failStep = "append-draw";
              }
              if (ok) {
                  ok = [device emptyReplyOp:colorCount > 1 ? IW087_PASS_MRT : IW087_PASS
                                      bytes:packet.data
                                     length:packet.size];
                  if (!ok) failStep = colorCount > 1 ? "IW087_PASS_MRT" : "IW087_PASS";
              }
              if (!ok)
                  iw_log_err("render087-failed", failStep ?: "unknown", "0x8703 pass rejected",
                             [device lastClientError]);
              if (ok) {
                  if (p.cStore & 1u)
                      [texture markResidentWritten];
                  else
                      [texture invalidateSample];
                  if (resolve) [resolve markResidentWritten];
                  for (uint32_t i = 1; i < colorCount; ++i) {
                      if (!extra.t[i]) continue;
                      if (s.s[i].store & 1u)
                          [extra.t[i] markResidentWritten];
                      else
                          [extra.t[i] invalidateSample];
                      if (extra.r[i]) [extra.r[i] markResidentWritten];
                  }
              }
              iw_free(&packet);
              return ok;
          }
          bool extended = false;
          for (NSUInteger i = 0; ok && i < draws.count; ++i)
              ok = [(IOSwineMetalDraw *)draws[i] appendTo:&packet extended:&extended retaining:samples];
          const IWBytes *bytes = &packet;
          if (ok && !rgba && [command canScanout:texture pass:pass] && [device configureScanout:pass]) {
              if ([command needsReadback:texture]) {
                  ok = [texture withLockedImage:^bool(IWImage image) {
                      return [device scanout:pass draws:bytes readback:&image deferred:NULL];
                  } readOnly:false];
              } else {
                  ok = [texture scanoutPass:pass draws:bytes];
              }
              if (ok) [command didScanout];
          } else if (ok)
              ok = [texture
                  withLockedImage:^bool(IWImage image) {
                    /* RGBA8 renders through the BGRA8 helper path with swapped channels. */
                    if (rgba && pass.load == 1) iw_swap_red_blue(image);
                    bool done = [device render:pass draws:bytes image:image extended:extended];
                    if (rgba) iw_swap_red_blue(image);
                    return done;
                  }
                         readOnly:false];
          /* Legacy fallback: 4x targets are rendered at 1x and resolved by copy. */
          if (ok && resolve)
              ok = [texture withLockedImage:^bool(IWImage src) {
                  return [resolve withLockedImage:^bool(IWImage dst) {
                      return iw_copy_image(src, (IWOrigin){0, 0, 0}, (IWSize){src.width, src.height, 1}, dst,
                                           (IWOrigin){0, 0, 0}, 4);
                  } readOnly:false];
              } readOnly:true];
          iw_free(&packet);
          return ok;
        }];
        _texture = nil;
        _resolve = nil;
        _draws = nil;
        _state = nil;
        for (uint32_t i = 0; i < IW087_MAX_COLORS; ++i) _extraTextures[i] = _extraResolves[i] = nil;
        _colorCount = 0;
    }
    _depthStencilState = nil;
    _depthTexture = _stencilTexture = nil;
    [super endEncoding];
}
@end
/* Each dispatch snapshots its bindings at encode time; the bytes behind a
 * buffer and indirect arguments are read at submission, after earlier work. */
@interface IWComputeBindings : NSObject {
  @public
    IOSwineMetalComputePipelineState *pipeline;
    IOSwineMetalBuffer *buffers[31];
    NSUInteger offsets[31], shared[31];
    IOSwineMetalTexture *textures[128];
    IOSwineMetalSampler *samplers[16];
}
@end
@implementation IWComputeBindings
- (IWComputeBindings *)snapshot {
    IWComputeBindings *s = [IWComputeBindings new];
    s->pipeline = pipeline;
    for (unsigned i = 0; i < 31; ++i) {
        s->buffers[i] = buffers[i]; s->offsets[i] = offsets[i]; s->shared[i] = shared[i];
    }
    for (unsigned i = 0; i < 128; ++i) s->textures[i] = textures[i];
    for (unsigned i = 0; i < 16; ++i) s->samplers[i] = samplers[i];
    return s;
}
- (bool)dispatch:(uint32_t)mode extent:(IWSize)extent local:(IWSize)local indirect:(IOSwineMetalBuffer *)indirect offset:(NSUInteger)offset {
    uint32_t head[] = {pipeline.handle, mode, (uint32_t)extent.width, (uint32_t)extent.height, (uint32_t)extent.depth,
                       (uint32_t)local.width, (uint32_t)local.height, (uint32_t)local.depth, 0};
    if (indirect) __builtin_memcpy(head+2,(const uint8_t *)indirect.contents+offset,12);
    IWBytes req = {0}, reply = {0};
    bool ok = iw_append(&req,head,sizeof(head));
    bool roots[31] = {false};
    size_t outputSize = 0;
    for (uint32_t i = 0; ok && i < 31; ++i) {
        IOSwineMetalBuffer *b = buffers[i];
        if (b) {
            uint32_t root = 0;
            while (root < i && buffers[root] != b) ++root;
            roots[i] = root == i;
            uint32_t binding[] = {roots[i] ? 0u : 4u, i, roots[i] ? (uint32_t)b.length : root, (uint32_t)offsets[i]};
            ok = iw_append(&req,binding,sizeof(binding)); ++head[8];
            if (roots[i]) {ok = ok && iw_append(&req,b.contents,b.length); outputSize += b.length;}
        }
        if (shared[i]) {
            uint32_t binding[] = {3,i,(uint32_t)shared[i]};
            ok = ok && iw_append(&req,binding,sizeof(binding)); ++head[8];
        }
    }
    NSMutableArray *keep = [NSMutableArray new];
    for (uint32_t i = 0; ok && i < 128; ++i) if (textures[i]) {
        uint32_t binding[] = {1,i,[textures[i] ensureResidentWithLoad:true retaining:keep]};
        ok = binding[2] && iw_append(&req,binding,sizeof(binding)); ++head[8];
    }
    for (uint32_t i = 0; ok && i < 16; ++i) if (samplers[i]) {
        uint32_t binding[] = {2,i,samplers[i].handle};
        ok = iw_append(&req,binding,sizeof(binding)); ++head[8];
    }
    if (ok) {
        __builtin_memcpy(req.data,head,sizeof(head));
        ok = [pipeline.device requestBytesOp:IW087_DISPATCH bytes:req.data length:req.size reply:&reply] && reply.size == outputSize;
        if (!ok)
            iw_log_err("compute-dispatch", "IW087_DISPATCH", "compute dispatch failed",
                       [pipeline.device lastClientError]);
    } else {
        iw_log_err("compute-dispatch", "encode", "compute binding/resource setup failed",
                   [pipeline.device lastClientError]);
    }
    if (ok) {
        size_t pos = 0;
        for (unsigned i = 0; i < 31; ++i) if (roots[i]) {
            __builtin_memcpy(buffers[i].contents,reply.data+pos,buffers[i].length);
            pos += buffers[i].length;
        }
        for (unsigned i = 0; i < 128; ++i) if (textures[i] && (pipeline->_writableTextures[i/32] & (1u << (i%32))))
            [textures[i] markResidentWritten];
    }
    iw_free(&req); iw_free(&reply); return ok;
}
@end

@interface IOSwineMetalComputeEncoder : IOSwineMetalEncoder {
    IWComputeBindings *_state;
}
@end
@implementation IOSwineMetalComputeEncoder
+ (void)initialize { adopt(self,"MTLComputeCommandEncoder"); }
- (instancetype)initWithCommand:(IOSwineMetalCommandBuffer *)command {
    if ((self = [super initWithCommand:command])) _state = [IWComputeBindings new];
    return self;
}
- (void)setComputePipelineState:(IOSwineMetalComputePipelineState *)p {
    if (![p isKindOfClass:[IOSwineMetalComputePipelineState class]] || p.device != self.device)
        [self.command recordError:@"Invalid compute pipeline state."];
    else _state->pipeline = p;
}
- (void)setBuffer:(IOSwineMetalBuffer *)b offset:(NSUInteger)offset atIndex:(NSUInteger)i {
    if (i >= 31 || (b && (![b isKindOfClass:[IOSwineMetalBuffer class]] || b.device != self.device || offset >= b.length)))
        [self.command recordError:@"Invalid compute buffer binding."];
    else { _state->buffers[i] = b; _state->offsets[i] = offset; }
}
- (void)setBuffers:(const IOSwineMetalBuffer *__unsafe_unretained *)buffers offsets:(const NSUInteger *)offsets withRange:(IWRange)range {
    if (range.location > 31 || range.length > 31-range.location || (range.length && (!buffers || !offsets)))
        [self.command recordError:@"Invalid compute buffer range."];
    else for (NSUInteger i = 0; i < range.length; ++i) [self setBuffer:(IOSwineMetalBuffer *)buffers[i] offset:offsets[i] atIndex:range.location+i];
}
- (void)setBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)i {
    if (i>=31 || !_state->buffers[i]) [self.command recordError:@"Missing compute buffer."];
    else [self setBuffer:_state->buffers[i] offset:offset atIndex:i];
}
- (void)setBytes:(const void *)p length:(NSUInteger)n atIndex:(NSUInteger)i {
    IOSwineMetalDevice *device = self.device;
    IOSwineMetalBuffer *b = n <= 4096 ? [device newBufferWithBytes:p length:n options:0] : nil;
    if (!b) [self.command recordError:@"Invalid inline compute bytes."];
    else [self setBuffer:b offset:0 atIndex:i];
}
- (void)setTexture:(IOSwineMetalTexture *)t atIndex:(NSUInteger)i {
    if (i>=128 || (t && (![t isKindOfClass:[IOSwineMetalTexture class]] || t.device!=self.device))) [self.command recordError:@"Invalid compute texture."];
    else _state->textures[i]=t;
}
- (void)setTextures:(const id __unsafe_unretained *)textures withRange:(IWRange)range {
    if (range.location>128 || range.length>128-range.location || (range.length && !textures)) [self.command recordError:@"Invalid compute texture range."];
    else for (NSUInteger i=0;i<range.length;++i) [self setTexture:textures[i] atIndex:range.location+i];
}
- (void)setSamplerState:(IOSwineMetalSampler *)s atIndex:(NSUInteger)i {
    if (i>=16 || (s && (![s isKindOfClass:[IOSwineMetalSampler class]] || s.device!=self.device))) [self.command recordError:@"Invalid compute sampler."];
    else _state->samplers[i]=s;
}
- (void)setThreadgroupMemoryLength:(NSUInteger)n atIndex:(NSUInteger)i {
    if (i>=31 || n>UINT32_MAX) [self.command recordError:@"Invalid compute threadgroup memory."];
    else _state->shared[i]=n;
}
- (void)encodeDispatch:(uint32_t)mode extent:(IWSize)extent local:(IWSize)local indirect:(IOSwineMetalBuffer *)indirect offset:(NSUInteger)offset {
    if (!_state->pipeline || !local.width || !local.height || !local.depth || local.width>UINT32_MAX || local.height>UINT32_MAX || local.depth>UINT32_MAX ||
        local.width > _state->pipeline.maxTotalThreadsPerThreadgroup / local.height / local.depth ||
        extent.width>UINT32_MAX || extent.height>UINT32_MAX || extent.depth>UINT32_MAX || (mode==2 &&
        (![indirect isKindOfClass:[IOSwineMetalBuffer class]] || indirect.device!=self.device || offset%4 || offset>indirect.length || indirect.length-offset<12))) {
        [self.command recordError:@"Invalid compute dispatch."]; return;
    }
    IWComputeBindings *s=[_state snapshot];
    for (unsigned i = 0; i < 128; ++i) {
        if (s->textures[i] && (s->pipeline->_writableTextures[i/32] & (1u << (i%32))))
            [self.command markIOSurfaceWrite:s->textures[i]];
    }
    [self.command record:^bool { return [s dispatch:mode extent:extent local:local indirect:indirect offset:offset]; }];
}
- (void)dispatchThreadgroups:(IWSize)groups threadsPerThreadgroup:(IWSize)local {
    [self encodeDispatch:0 extent:groups local:local indirect:nil offset:0];
}
- (void)dispatchThreads:(IWSize)threads threadsPerThreadgroup:(IWSize)local {
    [self encodeDispatch:1 extent:threads local:local indirect:nil offset:0];
}
- (void)dispatchThreadgroupsWithIndirectBuffer:(IOSwineMetalBuffer *)b indirectBufferOffset:(NSUInteger)off threadsPerThreadgroup:(IWSize)local {
    [self encodeDispatch:2 extent:(IWSize){0} local:local indirect:b offset:off];
}
/* Every helper dispatch already emits an ALL_COMMANDS memory barrier and
 * completes before the next operation. Residency hints require no extra work. */
- (void)memoryBarrierWithScope:(NSUInteger)scope { (void)scope; }
- (void)memoryBarrierWithResources:(const id __unsafe_unretained *)resources count:(NSUInteger)n { (void)resources; (void)n; }
- (void)useResource:(id)resource usage:(NSUInteger)usage { (void)resource; (void)usage; }
- (void)useResources:(const id __unsafe_unretained *)resources count:(NSUInteger)n usage:(NSUInteger)usage { (void)resources; (void)n; (void)usage; }
- (void)useHeap:(id)heap { (void)heap; }
- (void)useHeaps:(const id __unsafe_unretained *)heaps count:(NSUInteger)n { (void)heaps; (void)n; }
@end

@interface IOSwineMetalBlitEncoder : IOSwineMetalEncoder
@end
@implementation IOSwineMetalBlitEncoder
+ (void)initialize { adopt(self, "MTLBlitCommandEncoder"); }
- (bool)blitTexture:(IOSwineMetalTexture *)t {
    return [t isKindOfClass:[IOSwineMetalTexture class]] && t.device == self.command.commandQueue.device &&
           !t.framebufferOnly && t.sampleCount == 1 && t.storageMode != 3 &&
           !iw087_depth_format(t.pixelFormat) && !iw087_stencil_format(t.pixelFormat);
}
- (void)copyFromTexture:(IOSwineMetalTexture *)texture sourceSlice:(NSUInteger)slice sourceLevel:(NSUInteger)level
           sourceOrigin:(IWOrigin)origin sourceSize:(IWSize)size toBuffer:(IOSwineMetalBuffer *)buffer
      destinationOffset:(NSUInteger)offset destinationBytesPerRow:(NSUInteger)row destinationBytesPerImage:(NSUInteger)image {
    IOSwineMetalCommandBuffer *cmd = self.command;
    IOSwineMetalDevice *device = cmd.commandQueue.device;
    if (device.hasExtended087) {
        size_t bpp = [texture isKindOfClass:[IOSwineMetalTexture class]] ? iw_pixel_format_bpp(texture.pixelFormat) : 0;
        bool is3D = bpp && texture.textureType == Texture3D;
        NSUInteger mw = bpp ? mipDimension(texture.width, level) : 0;
        NSUInteger mh = bpp ? mipDimension(texture.height, level) : 0;
        NSUInteger md = bpp ? (is3D ? mipDimension(texture.depth, level) : 1) : 0;
        NSUInteger effRow = (!row && size.height == 1 && bpp &&
                             (texture.textureType == Texture1D || texture.textureType == Texture1DArray))
                                ? size.width * bpp
                                : row;
        bool nonEmpty = size.width && size.height && size.depth;
        size_t minImg = (effRow && size.height <= SIZE_MAX / effRow) ? (size_t)size.height * effRow : SIZE_MAX;
        size_t effImg = image ? image : minImg;
        bool ok = [self blitTexture:texture] && [buffer isKindOfClass:[IOSwineMetalBuffer class]] &&
                  buffer.device == texture.device && bpp &&
                  (is3D ? slice == 0 : slice < texture.residentLayerCount) &&
                  level < texture.mipmapLevelCount && origin.z <= md && size.depth <= md - origin.z &&
                  origin.x <= mw && size.width <= mw - origin.x &&
                  origin.y <= mh && size.height <= mh - origin.y && offset <= buffer.length &&
                  (!nonEmpty || (iw_rows_fit_bpp(buffer.length - offset, size.width, size.height, effRow, bpp) &&
                                 (!image || iw_rows_fit_bpp(image, size.width, size.height, effRow, bpp)) &&
                                 (size.depth == 1 || (effImg >= minImg && effImg <= (buffer.length - offset) / size.depth))));
        if (!ok) {
            [cmd recordError:@"Unsupported texture-to-buffer blit resources, subresource or bounds."];
            return;
        }
        [cmd markReadback:texture];
        if (!nonEmpty) return;
        [cmd record:^bool {
            if (iw087_color_format(texture.pixelFormat) &&
                ([texture hasResident] || level > 0 || slice > 0 || origin.z > 0 || size.depth > 1 ||
                 texture.textureType != Texture2D || texture.storageMode == 2)) {
                __attribute__((objc_precise_lifetime)) NSMutableArray *keep = [NSMutableArray new];
                if (![texture ensureResidentWithLoad:true retaining:keep]) return false;
                for (NSUInteger z = 0; z < size.depth; ++z) {
                    uint32_t srcSlice = (uint32_t)(is3D ? (origin.z + z) : slice);
                    if (![texture downloadResidentLevel:(uint32_t)level slice:srcSlice
                                                      x:(uint32_t)origin.x y:(uint32_t)origin.y
                                                  width:(uint32_t)size.width height:(uint32_t)size.height
                                                   into:(uint8_t *)buffer.contents + offset + z * effImg
                                                 stride:effRow])
                        return false;
                }
                return true;
            }
            return [texture withLockedImage:^bool(IWImage src) {
                if (bpp == 4)
                    return iw_copy_to_buffer(src, origin, size, buffer.contents, buffer.length, offset, effRow, image);
                return iw_get_bytes_bpp(src, bpp, (IWRegion){origin, size}, (uint8_t *)buffer.contents + offset, effRow);
            } readOnly:true];
        }];
        return;
    }
    if (![texture isKindOfClass:[IOSwineMetalTexture class]] || ![buffer isKindOfClass:[IOSwineMetalBuffer class]] ||
        texture.device != device || buffer.device != texture.device || texture.framebufferOnly || slice || level) {
        [cmd recordError:@"Unsupported blit resources, slice or mip level."];
        return;
    }
    [cmd markReadback:texture];
    [cmd record:^bool {
        return [texture withLockedImage:^bool(IWImage src) {
            return iw_copy_to_buffer(src, origin, size, buffer.contents, buffer.length, offset, row, image);
        } readOnly:true];
    }];
}
- (void)copyFromBuffer:(IOSwineMetalBuffer *)buffer sourceOffset:(NSUInteger)offset sourceBytesPerRow:(NSUInteger)row
     sourceBytesPerImage:(NSUInteger)image sourceSize:(IWSize)size toTexture:(IOSwineMetalTexture *)texture
        destinationSlice:(NSUInteger)slice destinationLevel:(NSUInteger)level destinationOrigin:(IWOrigin)origin {
    IOSwineMetalCommandBuffer *cmd = self.command;
    IOSwineMetalDevice *device = cmd.commandQueue.device;
    if (device.hasExtended087) {
        size_t bpp = [texture isKindOfClass:[IOSwineMetalTexture class]] ? iw_pixel_format_bpp(texture.pixelFormat) : 0;
        bool is3D = bpp && texture.textureType == Texture3D;
        NSUInteger mw = bpp ? mipDimension(texture.width, level) : 0;
        NSUInteger mh = bpp ? mipDimension(texture.height, level) : 0;
        NSUInteger md = bpp ? (is3D ? mipDimension(texture.depth, level) : 1) : 0;
        NSUInteger effRow = (!row && size.height == 1 && bpp &&
                             (texture.textureType == Texture1D || texture.textureType == Texture1DArray))
                                ? size.width * bpp
                                : row;
        bool nonEmpty = size.width && size.height && size.depth;
        size_t minImg = (effRow && size.height <= SIZE_MAX / effRow) ? (size_t)size.height * effRow : SIZE_MAX;
        size_t effImg = image ? image : minImg;
        bool ok = [buffer isKindOfClass:[IOSwineMetalBuffer class]] && [self blitTexture:texture] &&
                  buffer.device == texture.device && bpp &&
                  (is3D ? slice == 0 : slice < texture.residentLayerCount) &&
                  level < texture.mipmapLevelCount && origin.z <= md && size.depth <= md - origin.z &&
                  origin.x <= mw && size.width <= mw - origin.x &&
                  origin.y <= mh && size.height <= mh - origin.y && offset <= buffer.length &&
                  (!nonEmpty || (iw_rows_fit_bpp(buffer.length - offset, size.width, size.height, effRow, bpp) &&
                                 (!image || iw_rows_fit_bpp(image, size.width, size.height, effRow, bpp)) &&
                                 (size.depth == 1 || (effImg >= minImg && effImg <= (buffer.length - offset) / size.depth))));
        if (!ok) {
            [cmd recordError:@"Unsupported buffer-to-texture blit resources, subresource or bounds."];
            return;
        }
        if (!nonEmpty) return;
        [cmd markIOSurfaceWrite:texture];
        [cmd record:^bool {
            if (iw087_color_format(texture.pixelFormat)) {
                __attribute__((objc_precise_lifetime)) NSMutableArray *keep = [NSMutableArray new];
                bool fullLevel0 = (level == 0 && slice == 0 && texture.textureType == Texture2D &&
                                   origin.x == 0 && origin.y == 0 && size.width == mw && size.height == mh);
                if (![texture ensureResidentWithLoad:!fullLevel0 retaining:keep]) return false;
                bool written = true;
                for (NSUInteger z = 0; written && z < size.depth; ++z) {
                    uint32_t dstSlice = (uint32_t)(is3D ? (origin.z + z) : slice);
                    written = [texture uploadResidentLevel:(uint32_t)level slice:dstSlice
                                                         x:(uint32_t)origin.x y:(uint32_t)origin.y
                                                     width:(uint32_t)size.width height:(uint32_t)size.height
                                                     bytes:(const uint8_t *)buffer.contents + offset + z * effImg
                                                    stride:effRow];
                }
                if (written) [texture markResidentWritten];
                return written;
            }
            if (level || slice || origin.z || size.depth != 1) return true;
            return [texture withLockedImage:^bool(IWImage dst) {
                IWImage view = {dst.bytes, dst.length, dst.stride, dst.width, dst.height};
                return iw_copy_buffer_to_image(view, bpp, origin, (IWSize){size.width, size.height, 1}, buffer.contents,
                                               buffer.length, offset, effRow, image);
            } readOnly:false];
        }];
        return;
    }
    if (![buffer isKindOfClass:[IOSwineMetalBuffer class]] || ![self blitTexture:texture] ||
        buffer.device != texture.device || slice || size.depth > 1 || origin.z) {
        [cmd recordError:@"Unsupported buffer-to-texture blit resources or slice."];
        return;
    }
    /* Only level 0 has storage; higher levels are regenerated from it by sampling. */
    if (level) return;
    [cmd record:^bool {
        return [texture withLockedImage:^bool(IWImage dst) {
            size_t bpp = iw_pixel_format_bpp(texture.pixelFormat);
            IWImage view = {dst.bytes, dst.length, dst.stride, dst.width, dst.height};
            return iw_copy_buffer_to_image(view, bpp, origin, (IWSize){size.width, size.height, 1}, buffer.contents,
                                           buffer.length, offset, row, image);
        } readOnly:false];
    }];
}
- (void)copyFromBuffer:(IOSwineMetalBuffer *)buffer sourceOffset:(NSUInteger)offset sourceBytesPerRow:(NSUInteger)row
     sourceBytesPerImage:(NSUInteger)image sourceSize:(IWSize)size toTexture:(IOSwineMetalTexture *)texture
        destinationSlice:(NSUInteger)slice destinationLevel:(NSUInteger)level destinationOrigin:(IWOrigin)origin
                 options:(NSUInteger)options {
    if (options) { [self.command recordError:@"Blit options are unsupported."]; return; }
    [self copyFromBuffer:buffer sourceOffset:offset sourceBytesPerRow:row sourceBytesPerImage:image sourceSize:size
               toTexture:texture destinationSlice:slice destinationLevel:level destinationOrigin:origin];
}
- (void)copyFromTexture:(IOSwineMetalTexture *)src sourceSlice:(NSUInteger)srcSlice sourceLevel:(NSUInteger)srcLevel
           sourceOrigin:(IWOrigin)srcOrigin sourceSize:(IWSize)size toTexture:(IOSwineMetalTexture *)dst
       destinationSlice:(NSUInteger)dstSlice destinationLevel:(NSUInteger)dstLevel destinationOrigin:(IWOrigin)dstOrigin {
    IOSwineMetalCommandBuffer *cmd = self.command;
    IOSwineMetalDevice *device = cmd.commandQueue.device;
    if (device.hasExtended087) {
        bool nonEmpty = size.width && size.height;
        bool ok = [self blitTexture:src] && [self blitTexture:dst] && src.device == dst.device &&
                  src.pixelFormat == dst.pixelFormat && srcSlice < src.arrayLength &&
                  dstSlice < dst.arrayLength && srcLevel < src.mipmapLevelCount &&
                  dstLevel < dst.mipmapLevelCount && !srcOrigin.z && !dstOrigin.z && size.depth <= 1 &&
                  (!nonEmpty || size.depth == 1);
        NSUInteger smw = ok ? mipDimension(src.width, srcLevel) : 0;
        NSUInteger smh = ok ? mipDimension(src.height, srcLevel) : 0;
        NSUInteger dmw = ok ? mipDimension(dst.width, dstLevel) : 0;
        NSUInteger dmh = ok ? mipDimension(dst.height, dstLevel) : 0;
        if (ok) {
            ok = srcOrigin.x <= smw && size.width <= smw - srcOrigin.x &&
                 srcOrigin.y <= smh && size.height <= smh - srcOrigin.y &&
                 dstOrigin.x <= dmw && size.width <= dmw - dstOrigin.x &&
                 dstOrigin.y <= dmh && size.height <= dmh - dstOrigin.y;
        }
        if (ok && nonEmpty && [src residentRoot] == [dst residentRoot] && srcSlice == dstSlice && srcLevel == dstLevel &&
            srcOrigin.x < dstOrigin.x + size.width && dstOrigin.x < srcOrigin.x + size.width &&
            srcOrigin.y < dstOrigin.y + size.height && dstOrigin.y < srcOrigin.y + size.height)
            ok = false;
        if (!ok) {
            [cmd recordError:@"Unsupported texture-to-texture blit resources, format, subresource or overlap."];
            return;
        }
        if (!nonEmpty) return;
        [cmd markIOSurfaceWrite:dst];
        [cmd record:^bool {
            if (iw087_color_format(src.pixelFormat)) {
                __attribute__((objc_precise_lifetime)) NSMutableArray *keep = [NSMutableArray new];
                bool same = [src residentRoot] == [dst residentRoot];
                uint32_t srcId = [src ensureResidentWithLoad:true retaining:keep];
                bool fullDst0 = (dstLevel == 0 && dstSlice == 0 && dstOrigin.x == 0 && dstOrigin.y == 0 &&
                                 size.width == dmw && size.height == dmh);
                uint32_t dstId = same ? srcId : [dst ensureResidentWithLoad:!fullDst0 retaining:keep];
                if (!srcId || !dstId) return false;
                IWBytes req = {0};
                bool sent = iw087_append_copy_req(&req.data, &req.size, &req.capacity,
                                                  (IW087Ref){srcId, (uint32_t)srcLevel, (uint32_t)srcSlice},
                                                  (uint32_t)srcOrigin.x, (uint32_t)srcOrigin.y,
                                                  (IW087Ref){dstId, (uint32_t)dstLevel, (uint32_t)dstSlice},
                                                  (uint32_t)dstOrigin.x, (uint32_t)dstOrigin.y,
                                                  (uint32_t)size.width, (uint32_t)size.height) &&
                            [device emptyReplyOp:IW087_COPY bytes:req.data length:req.size];
                iw_free(&req);
                if (sent) [dst markResidentWritten];
                return sent;
            }
            if (srcLevel || dstLevel || srcSlice || dstSlice) return true;
            size_t bpp = iw_pixel_format_bpp(src.pixelFormat);
            IWSize region = {size.width, size.height, 1};
            if (src == dst)
                return [src withLockedImage:^bool(IWImage im) {
                    return iw_copy_image(im, srcOrigin, region, im, dstOrigin, bpp);
                } readOnly:false];
            return [src withLockedImage:^bool(IWImage from) {
                return [dst withLockedImage:^bool(IWImage to) {
                    return iw_copy_image(from, srcOrigin, region, to, dstOrigin, bpp);
                } readOnly:false];
            } readOnly:true];
        }];
        return;
    }
    if (![self blitTexture:src] || ![self blitTexture:dst] || src.device != dst.device ||
        src.pixelFormat != dst.pixelFormat || srcSlice || dstSlice || srcLevel != dstLevel || size.depth > 1 ||
        srcOrigin.z || dstOrigin.z) {
        [cmd recordError:@"Unsupported texture-to-texture blit resources, format or subresource."];
        return;
    }
    if (srcLevel) return;
    [cmd record:^bool {
        size_t bpp = iw_pixel_format_bpp(src.pixelFormat);
        IWSize region = {size.width, size.height, 1};
        if (src == dst)
            return [src withLockedImage:^bool(IWImage im) {
                return iw_copy_image(im, srcOrigin, region, im, dstOrigin, bpp);
            } readOnly:false];
        return [src withLockedImage:^bool(IWImage from) {
            return [dst withLockedImage:^bool(IWImage to) {
                return iw_copy_image(from, srcOrigin, region, to, dstOrigin, bpp);
            } readOnly:false];
        } readOnly:true];
    }];
}
- (void)copyFromTexture:(IOSwineMetalTexture *)src toTexture:(IOSwineMetalTexture *)dst {
    if (![self blitTexture:src] || ![self blitTexture:dst] || src.width != dst.width || src.height != dst.height) {
        [self.command recordError:@"Unsupported whole-texture blit."];
        return;
    }
    [self copyFromTexture:src sourceSlice:0 sourceLevel:0 sourceOrigin:(IWOrigin){0, 0, 0}
               sourceSize:(IWSize){src.width, src.height, 1} toTexture:dst destinationSlice:0 destinationLevel:0
        destinationOrigin:(IWOrigin){0, 0, 0}];
}
- (void)generateMipmapsForTexture:(IOSwineMetalTexture *)texture {
    IOSwineMetalCommandBuffer *cmd = self.command;
    IOSwineMetalDevice *device = cmd.commandQueue.device;
    if (![self blitTexture:texture]) {
        [cmd recordError:@"Unsupported mipmap generation texture."];
        return;
    }
    if (!device.hasExtended087 || !iw087_color_format(texture.pixelFormat)) return;
    if (!(iw087_caps_usage(&device->_caps, texture.pixelFormat, 1) & IW087_USAGE_MIP_BLIT)) {
        [cmd recordError:@"Mipmap generation is unsupported for this pixel format."];
        return;
    }
    if (texture.mipmapLevelCount <= 1) return;
    [cmd markIOSurfaceWrite:texture];
    [cmd record:^bool {
        __attribute__((objc_precise_lifetime)) NSMutableArray *keep = [NSMutableArray new];
        uint32_t imgId = [texture ensureResidentWithLoad:true retaining:keep];
        if (!imgId) return false;
        IWBytes req = {0};
        bool sent = iw087_append_mips_req(&req.data, &req.size, &req.capacity, imgId) &&
                    [device emptyReplyOp:IW087_MIPS bytes:req.data length:req.size];
        iw_free(&req);
        if (sent) [texture markResidentWritten];
        return sent;
    }];
}
- (void)fillBuffer:(IOSwineMetalBuffer *)buffer range:(IWRange)range value:(uint8_t)value {
    IOSwineMetalCommandBuffer *cmd = self.command;
    if (![buffer isKindOfClass:[IOSwineMetalBuffer class]] || buffer.device != cmd.commandQueue.device ||
        range.location > buffer.length || range.length > buffer.length - range.location || !buffer.contents) {
        [cmd recordError:@"Invalid fillBuffer range."];
        return;
    }
    [cmd record:^bool {
        return iw_fill_range(buffer.contents, buffer.length, range.location, range.length, value);
    }];
}
- (void)copyFromBuffer:(IOSwineMetalBuffer *)src sourceOffset:(NSUInteger)srcOffset toBuffer:(IOSwineMetalBuffer *)dst
     destinationOffset:(NSUInteger)dstOffset size:(NSUInteger)size {
    IOSwineMetalCommandBuffer *cmd = self.command;
    if (![src isKindOfClass:[IOSwineMetalBuffer class]] || ![dst isKindOfClass:[IOSwineMetalBuffer class]] ||
        src.device != cmd.commandQueue.device || dst.device != src.device || srcOffset > src.length ||
        size > src.length - srcOffset || dstOffset > dst.length || size > dst.length - dstOffset) {
        [cmd recordError:@"Invalid buffer-to-buffer copy."];
        return;
    }
    [cmd record:^bool {
        if (size) __builtin_memmove((uint8_t *)dst.contents + dstOffset, (uint8_t *)src.contents + srcOffset, size);
        return true;
    }];
}
- (void)synchronizeResource:(id)resource { (void)resource; }
- (void)optimizeContentsForGPUAccess:(id)texture { (void)texture; }
- (void)updateFence:(id)fence { (void)fence; }
- (void)waitForFence:(id)fence { (void)fence; }
@end


@implementation IOSwineMetalCommandBuffer
- (instancetype)initWithQueue:(IOSwineMetalCommandQueue *)queue retainedReferences:(bool)retained
                 errorOptions:(NSUInteger)errorOptions {
    if (!(self = [super init]) || !adopt([IOSwineMetalCommandBuffer class], "MTLCommandBuffer")) return nil;
    adopt([IOSwineMetalCommandBuffer class], "MTLCommandBufferSPI");
    _commandQueue = queue;
    _retainedReferences = retained;
    _errorOptions = errorOptions;
    _condition = [NSCondition new];
    _operations = [NSMutableArray new];
    _presentations = [NSMutableArray new];
    _iosurfaceWrites = [NSMutableArray new];
    _scheduledHandlers = [NSMutableArray new];
    _completedHandlers = [NSMutableArray new];
    return self;
}
- (instancetype)initWithQueue:(IOSwineMetalCommandQueue *)queue {
    return [self initWithQueue:queue retainedReferences:true errorOptions:0];
}
- (IOSwineMetalDevice *)device { return _commandQueue.device; }
- (bool)retainedReferences { return _retainedReferences; }
- (NSUInteger)errorOptions { return _errorOptions; }
- (void)setErrorOptions:(NSUInteger)options { _errorOptions = options; }
- (NSUInteger)protectionOptions {
    [_condition lock];
    NSUInteger value = _protectionOptions;
    [_condition unlock];
    return value;
}
- (void)setProtectionOptions:(NSUInteger)options {
    [_condition lock];
    if (_status < IWCommitted) _protectionOptions = options;
    [_condition unlock];
}
- (void)setResponsibleTaskIDs:(const uint32_t *)ids count:(uint32_t)count {
    (void)ids;
    (void)count;
}
- (NSMutableDictionary *)userDictionary {
    [_condition lock];
    if (!_userDictionary) _userDictionary = [NSMutableDictionary new];
    NSMutableDictionary *dict = _userDictionary;
    [_condition unlock];
    return dict;
}
- (double)GPUStartTime { return 0.0; }
- (double)GPUEndTime { return 0.0; }
- (double)kernelStartTime { return 0.0; }
- (double)kernelEndTime { return 0.0; }
- (void)pushDebugGroup:(NSString *)string { (void)string; }
- (void)popDebugGroup {}
- (NSUInteger)status {
    [_condition lock]; enum IWStatus value = _status; [_condition unlock]; return value;
}
- (NSError *)error {
    [_condition lock]; NSError *value = _error; [_condition unlock]; return value;
}
- (void)recordError:(NSString *)reason {
    [_condition lock];
    if (_status < IWCommitted && !_error) _error = pluginError(3, reason);
    [_condition unlock];
}
- (void)record:(IWWork)work { [_operations addObject:[work copy]]; }
- (void)finishEncoder { _encoderOpen = false; }
- (void)markReadback:(IOSwineMetalTexture *)texture {
    // Multiple distinct CPU sources make the command ineligible for direct presentation.
    if (_blitSource && _blitSource != texture) _multipleBlitSources = true;
    _blitSource = texture;
}
- (void)markIOSurfaceWrite:(IOSwineMetalTexture *)texture {
    if (texture && texture.iosurface && _iosurfaceWrites && ![_iosurfaceWrites containsObject:texture])
        [_iosurfaceWrites addObject:texture];
}
- (bool)needsReadback:(IOSwineMetalTexture *)texture {return texture == _blitSource;}
- (void)didScanout { _scannedOut = true; }
- (bool)canScanout:(IOSwineMetalTexture *)texture pass:(IWPass)pass {
    return _renderCount == 1 && !_multipleBlitSources && pass.load == LoadClear && pass.store == Store && texture.iosurface &&
           _scanoutCandidate == texture;
}
- (bool)canEncode {
    if (!_encoderOpen && self.status < IWCommitted) return true;
    [self recordError:@"Cannot encode after commit or while another encoder is open."];
    return false;
}
- (void)enqueue {
    [_condition lock];
    if (_status == IWNew) iw_transition(&_status, IWEnqueued);
    [_condition unlock];
}
- (void)addScheduledHandler:(IWCommandHandler)block {
    if (!block) return;
    IWCommandHandler copy = [block copy];
    bool invokeNow = false;
    enum IWStatus st;
    [_condition lock];
    st = _status;
    if (_status < IWCommitted && _scheduledHandlers) {
        [_scheduledHandlers addObject:copy];
    } else if (_status >= IWScheduled) {
        invokeNow = true;
    }
    [_condition unlock];
    if (iw_metal_trace()) {
        static const char *const k[] = {"cb", "status", "immediate"};
        const uint64_t v[] = {(uint64_t)(uintptr_t)self, (uint64_t)st, invokeNow ? 1u : 0u};
        iw_log_kv("trace-addScheduledHandler", k, v, 3);
    }
    if (invokeNow) copy(self);
}
- (void)addCompletedHandler:(IWCommandHandler)block {
    if (!block) return;
    IWCommandHandler copy = [block copy];
    bool invokeNow = false;
    enum IWStatus st;
    [_condition lock];
    st = _status;
    if (_status < IWCompleted && _completedHandlers) {
        [_completedHandlers addObject:copy];
    } else if (_status >= IWCompleted) {
        invokeNow = true;
    }
    [_condition unlock];
    if (iw_metal_trace()) {
        static const char *const k[] = {"cb", "status", "immediate"};
        const uint64_t v[] = {(uint64_t)(uintptr_t)self, (uint64_t)st, invokeNow ? 1u : 0u};
        iw_log_kv("trace-addCompletedHandler", k, v, 3);
    }
    if (invokeNow) copy(self);
}
- (void)encodeSignalEvent:(id)event value:(uint64_t)value {
    if (![self canEncode] || !event) return;
    [self record:^bool {
        if ([event respondsToSelector:@selector(setSignaledValue:)])
            [(id<IWEvent>)event setSignaledValue:value];
        return true;
    }];
}
- (void)encodeWaitForEvent:(id)event value:(uint64_t)value {
    (void)event; (void)value;
    [self canEncode];
}
static bool attachmentFits(IOSwineMetalTexture *t, id device) {
    return [t isKindOfClass:[IOSwineMetalTexture class]] && t.device == device;
}
/* Color slots 1..7 (metal-mrt-v1): the 087 rules of slot 0, sized like slot 0. */
static bool colorSlotFits(MTLRenderPassColorAttachmentDescriptor *color, IOSwineMetalDevice *device,
                          NSUInteger samples, NSUInteger passW, NSUInteger passH, NSUInteger *outStore) {
    IOSwineMetalTexture *t = color.texture, *r = color.resolveTexture;
    NSUInteger store = color.storeAction;
    NSUInteger eff = store == 4 ? (r ? 2 : (t.storageMode == 3 ? 0 : Store)) : store;
    bool resolving = eff == 2 || eff == 3;
    if (!attachmentFits(t, device) || !iw087_color_format(t.pixelFormat) || (t.usage && !(t.usage & 4)) ||
        color.loadAction > LoadClear || store > 4 || color.level >= t.mipmapLevelCount ||
        color.slice >= t.arrayLength || color.depthPlane || t.sampleCount != samples ||
        resolving != (r != nil) || mipDimension(t.width, color.level) != passW ||
        mipDimension(t.height, color.level) != passH ||
        (t.storageMode == 3 && (color.loadAction == 1 || (eff & 1u))))
        return false;
    if (resolving &&
        !(samples == 4 && attachmentFits(r, device) && r != t && r.sampleCount == 1 &&
          r.pixelFormat == t.pixelFormat && color.resolveLevel < r.mipmapLevelCount &&
          color.resolveSlice < r.arrayLength && mipDimension(r.width, color.resolveLevel) == passW &&
          mipDimension(r.height, color.resolveLevel) == passH && r.storageMode != 3 && !color.resolveDepthPlane &&
          (!r.usage || (r.usage & 4)) && (eff == 2 || t.storageMode != 3)))
        return false;
    *outStore = eff;
    return true;
}
- (IOSwineMetalRenderEncoder *)renderCommandEncoderWithDescriptor:(MTLRenderPassDescriptor *)desc {
    if (![self canEncode]) return nil;
    MTLRenderPassColorAttachmentDescriptor *color = desc.colorAttachments[0];
    MTLRenderPassDepthAttachmentDescriptor *depth = desc.depthAttachment;
    MTLRenderPassStencilAttachmentDescriptor *stencil = desc.stencilAttachment;
    IOSwineMetalTexture *texture = color.texture, *resolve = color.resolveTexture;
    IOSwineMetalTexture *depthTexture = depth.texture, *stencilTexture = stencil.texture;
    NSUInteger store = color.storeAction, samples = texture.sampleCount;
    NSUInteger effStore = store == 4 ? (resolve ? 2 : (texture.storageMode == 3 ? 0 : Store)) : store;
    bool resolving = effStore == 2 || effStore == 3; /* MultisampleResolve / StoreAndMultisampleResolve */
    bool ext087 = self.device.hasExtended087;
    bool ok = attachmentFits(texture, self.device) &&
              (ext087 ? iw087_color_format(texture.pixelFormat)
                      : (texture.pixelFormat == BGRA8Unorm || texture.pixelFormat == IW_RGBA8Unorm)) &&
              (!texture.usage || (texture.usage & 4)) && color.loadAction <= LoadClear && store <= 4 &&
              (ext087 ? (color.level < texture.mipmapLevelCount && color.slice < texture.arrayLength)
                      : (!color.level && !color.slice)) &&
              !color.depthPlane && (samples == 1 || samples == 4) && resolving == (resolve != nil);
    NSUInteger passW = ok ? mipDimension(texture.width, color.level) : 0;
    NSUInteger passH = ok ? mipDimension(texture.height, color.level) : 0;
    if (ok && ext087 && texture.storageMode == 3 && (color.loadAction == 1 || (effStore & 1u))) ok = false;
    if (ok && resolving) {
        ok = samples == 4 && attachmentFits(resolve, self.device) && resolve != texture &&
             resolve.sampleCount == 1 && resolve.pixelFormat == texture.pixelFormat &&
             (ext087 ? (color.resolveLevel < resolve.mipmapLevelCount && color.resolveSlice < resolve.arrayLength &&
                        mipDimension(resolve.width, color.resolveLevel) == passW &&
                        mipDimension(resolve.height, color.resolveLevel) == passH && resolve.storageMode != 3)
                     : (resolve.width == texture.width && resolve.height == texture.height &&
                        !color.resolveLevel && !color.resolveSlice)) &&
             !color.resolveDepthPlane && (!resolve.usage || (resolve.usage & 4)) &&
             (effStore == 2 || texture.storageMode != 3);
    }
    if (ok && depthTexture) {
        NSUInteger dStore = depth.storeAction == 4 ? (depthTexture.storageMode == 3 ? 0 : Store) : depth.storeAction;
        ok = attachmentFits(depthTexture, self.device) && iw087_depth_format(depthTexture.pixelFormat) &&
             depthTexture.sampleCount == samples &&
             (ext087 ? (depth.level < depthTexture.mipmapLevelCount && depth.slice < depthTexture.arrayLength &&
                        mipDimension(depthTexture.width, depth.level) == passW &&
                        mipDimension(depthTexture.height, depth.level) == passH &&
                        !(depthTexture.storageMode == 3 && (depth.loadAction == 1 || (dStore & 1u))) &&
                        depth.clearDepth >= 0.0 && depth.clearDepth <= 1.0)
                     : (depthTexture.width == texture.width && depthTexture.height == texture.height &&
                        !depth.level && !depth.slice)) &&
             !depth.depthPlane && depth.loadAction <= LoadClear && (depth.storeAction <= Store || depth.storeAction == 4) &&
             !depth.resolveTexture && __builtin_isfinite(depth.clearDepth);
    }
    if (ok && stencilTexture) {
        NSUInteger sStore = stencil.storeAction == 4 ? (stencilTexture.storageMode == 3 ? 0 : Store) : stencil.storeAction;
        ok = attachmentFits(stencilTexture, self.device) && iw087_stencil_format(stencilTexture.pixelFormat) &&
             stencilTexture.sampleCount == samples &&
             (ext087 ? (stencil.level < stencilTexture.mipmapLevelCount && stencil.slice < stencilTexture.arrayLength &&
                        mipDimension(stencilTexture.width, stencil.level) == passW &&
                        mipDimension(stencilTexture.height, stencil.level) == passH &&
                        !(stencilTexture.storageMode == 3 &&
                          (stencil.loadAction == 1 || (sStore & 1u))) &&
                        (!depthTexture || (depthTexture == stencilTexture && depth.level == stencil.level &&
                                           depth.slice == stencil.slice)))
                     : (stencilTexture.width == texture.width && stencilTexture.height == texture.height &&
                        !stencil.level && !stencil.slice &&
                        (!depthTexture || depthTexture == stencilTexture ||
                         depthTexture.pixelFormat == IW_Depth32Float))) &&
             !stencil.depthPlane && stencil.loadAction <= LoadClear &&
             (stencil.storeAction <= Store || stencil.storeAction == 4) &&
             !stencil.resolveTexture;
    }
    if (ok && !self.device.remote)
        ok = color.loadAction == LoadClear && effStore == Store && samples == 1 && !depthTexture && !stencilTexture;
    if (!ok) {
        static const char *const k[] = {"ext087", "fmt", "samples", "storage", "usage", "load", "store",
                                        "resolve", "depthFmt", "stencilFmt"};
        const uint64_t v[] = {ext087 ? 1 : 0, texture ? texture.pixelFormat : 0, samples,
                              texture ? texture.storageMode : 0, texture ? texture.usage : 0,
                              color ? color.loadAction : 0, store, resolve != nil ? 1 : 0,
                              depthTexture ? depthTexture.pixelFormat : 0,
                              stencilTexture ? stencilTexture.pixelFormat : 0};
        iw_log_kv("renderpass-reject", k, v, 10);
        [self recordError:ext087
                              ? @"Unsupported render pass attachments, subresource, memoryless action or resolve."
                              : @"Unsupported render pass: expected one BGRA8/RGBA8 color attachment (1x or 4x with "
                                 "a matching resolve) and optional D32/S8/D32S8 attachments at level 0."];
        /* Return an error-recorded no-op encoder instead of nil: RenderBox
         * caches [encoder methodForSelector:@selector(setScissorRect:)] and
         * branches directly via blraaz without nil-checking the encoder. */
        _encoderOpen = true;
        return [[IOSwineMetalRenderEncoder alloc] initWithCommand:self];
    }
    NSUInteger extraStores[IW087_MAX_COLORS] = {0}, colorCount = 1;
    for (NSUInteger i = 1; i < IW087_MAX_COLORS; ++i) {
        MTLRenderPassColorAttachmentDescriptor *extra = desc.colorAttachments[i];
        IOSwineMetalTexture *t = extra.texture;
        if (!t) continue;
        colorCount = i + 1;
        uint64_t why = 0;
        if (!self.device.hasMultipleRenderTargets)
            why = 1;
        else if (!colorSlotFits(extra, self.device, samples, passW, passH, &extraStores[i]))
            why = 2;
        if (why) {
            static const char *const k[] = {"slot", "why", "fmt", "samples", "storage", "usage", "load", "store",
                                            "resolve", "w", "h"};
            const uint64_t v[] = {i, why, t.pixelFormat, t.sampleCount, t.storageMode, t.usage, extra.loadAction,
                                  extra.storeAction, extra.resolveTexture != nil, t.width, t.height};
            iw_log_kv("renderpass-mrt-reject", k, v, 11);
            [self recordError:why == 1 ? @"Multiple color attachments require a metal-mrt-v1 helper."
                                       : @"Unsupported extra color attachment, subresource, action or resolve."];
            _encoderOpen = true;
            return [[IOSwineMetalRenderEncoder alloc] initWithCommand:self];
        }
    }
    IOSwineMetalRenderEncoder *encoder = [[IOSwineMetalRenderEncoder alloc] initWithCommand:self];
    ++_renderCount;
    if (self.device.remote) {
        if (ext087) {
            [encoder configure:texture color:color];
            [encoder configureResolve:resolve color:color depth:depth stencil:stencil];
            encoder->_passSamples = samples;
            for (NSUInteger i = 1; i < colorCount; ++i) {
                MTLRenderPassColorAttachmentDescriptor *extra = desc.colorAttachments[i];
                if (extra.texture)
                    [encoder configureSlot:i texture:extra.texture resolve:extra.resolveTexture color:extra
                                     store:extraStores[i]];
            }
        } else {
            /* Legacy fallback: a discard-and-resolve pass renders straight into the resolve
             * target; otherwise render the 4x shadow at 1x and copy afterwards. */
            bool direct = effStore == 2 && color.loadAction != 1;
            [encoder configure:direct ? resolve : texture color:color];
            [encoder configureResolve:direct ? nil : resolve color:color depth:depth stencil:stencil];
            encoder->_passSamples = samples;
            if (resolving) [encoder setStoreForResolve];
        }
    } else {
        IWColor value = color.clearColor;
        [self record:^bool {
          return [texture
              withLockedImage:^bool(IWImage target) {
                return iw_submit_clear(target, value);
              }
                     readOnly:false];
        }];
    }
    _encoderOpen = true;
    return encoder;
}
- (IOSwineMetalBlitEncoder *)blitCommandEncoder {
    if (![self canEncode]) return nil;
    _encoderOpen = true;
    return [[IOSwineMetalBlitEncoder alloc] initWithCommand:self];
}
- (id)computeCommandEncoder { return [self computeCommandEncoderWithDispatchType:0]; }
- (id)computeCommandEncoderWithDispatchType:(NSUInteger)type {
    if (![self canEncode] || type>1 || !(self.device->_caps.flags & IW087_CAP_COMPUTE)) return nil;
    _encoderOpen = true;
    return [[IOSwineMetalComputeEncoder alloc] initWithCommand:self];
}
- (void)presentDrawable:(id<IWPresentable>)drawable {
    iw_install_drawable_hooks();
    if (![self canEncode]) {
        iw_log_err("presentDrawable-reject", "canEncode", "command buffer already committed or encoder open", NULL);
        return;
    }
    IOSwineMetalTexture *texture = drawable.texture;
    if (![texture isKindOfClass:[IOSwineMetalTexture class]] || texture.device != self.device) {
        iw_log_err("presentDrawable-reject", "device-check",
                   texture ? "drawable texture does not belong to this device" : "drawable texture is nil", NULL);
        [self recordError:@"Drawable does not belong to this command queue's device."];
        return;
    }
    [_presentations addObject:drawable];
    if (iw_metal_trace()) {
        static const char *const k[] = {"cb", "drawable", "w", "h", "presents"};
        const uint64_t v[] = {(uint64_t)(uintptr_t)self, (uint64_t)(uintptr_t)drawable,
                              texture.width, texture.height, _presentations.count};
        iw_log_kv("trace-presentDrawable", k, v, 5);
    }
}
- (void)presentDrawable:(id<IWPresentable>)drawable atTime:(double)presentationTime {
    (void)presentationTime;
    [self presentDrawable:drawable];
}
- (void)presentDrawable:(id<IWPresentable>)drawable afterMinimumDuration:(double)duration {
    (void)duration;
    [self presentDrawable:drawable];
}
- (void)commit {
    /* Metal command buffers are encoded by one thread. Queue submissions
     * serialize on the device; scheduled/completed/presented handlers and
     * drawable presentation run outside device and condition locks. */
    NSMutableArray *scheduled = nil, *completed = nil, *operations = nil, *presentations = nil, *iosurfaceWrites = nil;
    bool ok = false;
    bool trace = iw_metal_trace();
    const char *failStage = NULL;
    [_condition lock];
    if (_status == IWNew) iw_transition(&_status, IWEnqueued);
    if (!iw_transition(&_status, IWCommitted)) {
        [_condition unlock];
        return;
    }
    if (_encoderOpen && !_error) {
        _error = pluginError(3, @"An encoder was not ended before commit.");
        failStage = "encoder-open";
    }
    if (_protectionOptions && !_error) {
        _error = pluginError(3, @"Protected command buffer options are unsupported.");
        failStage = "protection-options";
    }
    scheduled = _scheduledHandlers;
    operations = _operations;
    presentations = _presentations;
    iosurfaceWrites = _iosurfaceWrites;
    _scheduledHandlers = nil;
    _operations = nil;
    _presentations = nil;
    _iosurfaceWrites = nil;
    ok = !_error;
    if (!ok && !failStage) failStage = "encode-error";
    iw_transition(&_status, ok ? IWScheduled : IWError);
    [_condition broadcast];
    [_condition unlock];

    if (trace) {
        static const char *const k[] = {"cb", "ops", "presents", "iosurfWrites", "sched", "ok"};
        const uint64_t v[] = {(uint64_t)(uintptr_t)self, operations.count, presentations.count,
                              iosurfaceWrites.count, scheduled.count, ok ? 1u : 0u};
        iw_log_kv("trace-commit-enter", k, v, 6);
    }

    NSError *submissionError = nil;
    @try {
        for (NSUInteger i = 0; i < scheduled.count; ++i) {
            if (trace) {
                static const char *const k[] = {"cb", "idx", "count"};
                const uint64_t v[] = {(uint64_t)(uintptr_t)self, i, scheduled.count};
                iw_log_kv("trace-scheduled-fire", k, v, 3);
            }
            ((IWCommandHandler)scheduled[i])(self);
        }
        if (ok) {
            /* Legacy direct present: only a lone framebuffer-only pass with no blit read
             * skips the full-image reply; anything else keeps the CPU render path. */
            if (presentations.count == 1 && operations.count == 1) {
                IOSwineMetalTexture *tex = [(id<IWPresentable>)presentations[0] texture];
                if (tex.framebufferOnly && ![self needsReadback:tex]) _scanoutCandidate = tex;
            }
            @synchronized (self.device) {
                for (NSUInteger i = 0; ok && i < operations.count; ++i) {
                    IWWork work = operations[i];
                    ok = work();
                    if (!ok) failStage = "operation";
                }
                if (ok && presentations.count == 1 && !_scannedOut && !_multipleBlitSources &&
                    self.device.hasExtended087 && (self.device->_caps.flags & IW087_CAP_PRESENT)) {
                    IOSwineMetalTexture *tex = [(id<IWPresentable>)presentations[0] texture];
                    if (tex.iosurface && [tex isGpuDirty] && ![self needsReadback:tex] &&
                        (tex.pixelFormat == BGRA8Unorm || tex.pixelFormat == IW_RGBA8Unorm) &&
                        tex.sampleCount == 1 &&
                        [self.device configureScanoutWidth:(uint32_t)tex.width height:(uint32_t)tex.height]) {
                        __attribute__((objc_precise_lifetime)) NSMutableArray *keep = [NSMutableArray new];
                        uint32_t imgId = [tex ensureResidentWithLoad:false retaining:keep];
                        IWBytes req = {0};
                        bool presented = imgId &&
                                         iw087_append_present_req(&req.data, &req.size, &req.capacity,
                                                                  (IW087Ref){imgId, 0, 0}) &&
                                         [self.device emptyReplyOp:IW087_PRESENT bytes:req.data length:req.size];
                        iw_free(&req);
                        if (presented) _scannedOut = true;
                    }
                }
                IOSwineMetalTexture *scannedTex =
                    (_scannedOut && presentations.count == 1) ? [(id<IWPresentable>)presentations[0] texture] : nil;
                if (ok && !_scannedOut) {
                    for (NSUInteger i = 0; ok && i < presentations.count; ++i) {
                        IOSwineMetalTexture *tex = [(id<IWPresentable>)presentations[i] texture];
                        if ([tex isGpuDirty]) {
                            ok = [tex syncResidentToCPU];
                            if (!ok) failStage = "present-sync-cpu";
                        }
                    }
                }
                /* Also sync IOSurface-backed textures written without presentDrawable:
                 * (e.g. CMPMetalLayer/Skiko setting CALayer.contents = iosurface, or
                 * presentsWithTransaction = YES calling [drawable present] after commit). */
                if (ok) {
                    for (NSUInteger i = 0; ok && i < iosurfaceWrites.count; ++i) {
                        IOSwineMetalTexture *tex = iosurfaceWrites[i];
                        if (tex == scannedTex) continue;
                        if ([tex isGpuDirty]) {
                            ok = [tex syncResidentToCPU];
                            if (!ok) failStage = "iosurface-sync-cpu";
                        }
                    }
                }
                if (ok && self.device.remote && !_scannedOut) {
                    ok = [self.device sync];
                    if (!ok) failStage = "device-sync";
                }
                if (ok && presentations.count && !_scannedOut)
                    [self.device endScanout];
            }
            if (ok) {
                for (NSUInteger i = 0; i < presentations.count; ++i) {
                    id<IWPresentable> drawable = presentations[i];
                    [drawable present];
                    iw_fire_drawable_presented(drawable);
                }
            }
        }
    } @catch (id exception) {
        ok = false;
        failStage = "exception";
        submissionError = pluginError(4, [exception description] ?: @"Command buffer exception.");
    } @finally {
        NSError *errToLog = nil;
        _scanoutCandidate = nil;
        [_condition lock];
        if (!ok && !_error)
            _error = submissionError
                         ?: pluginError(4, @"Metal submission, helper completion or IOSurface copy failed.");
        if (!ok) errToLog = _error;
        if (_status < IWCompleted)
            iw_transition(&_status, ok ? IWCompleted : IWError);
        completed = _completedHandlers;
        _completedHandlers = nil;
        [_condition broadcast];
        [_condition unlock];
        if (!ok) {
            const char *desc = errToLog ? errToLog.description.UTF8String : "unknown";
            iw_log_err("commit-failed", failStage ?: "unknown", desc, [self.device lastClientError]);
        }
    }
    if (trace) {
        static const char *const k[] = {"cb", "ok", "status", "scannedOut", "completed"};
        const uint64_t v[] = {(uint64_t)(uintptr_t)self, ok ? 1u : 0u, (uint64_t)self.status,
                              _scannedOut ? 1u : 0u, completed.count};
        iw_log_kv("trace-commit-exit", k, v, 5);
    }
    for (NSUInteger i = 0; i < completed.count; ++i)
        ((IWCommandHandler)completed[i])(self);
}
- (bool)commitAndWaitUntilSubmitted {
    [self commit];
    [self waitUntilScheduled];
    return self.status != IWError;
}
- (void)waitUntilScheduled {
    [_condition lock];
    while (_status < IWScheduled) [_condition wait];
    [_condition unlock];
}
- (void)waitUntilCompleted {
    [_condition lock];
    while (_status < IWCompleted) [_condition wait];
    [_condition unlock];
}
@end

/* PAC-safe ObjC method swizzling for 23G90 CAMetalDrawable / CAMetalLayer:
 * - Ensures addPresentedHandler: callbacks ALWAYS fire after present /
 *   presentAtTime: / presentAfterMinimumDuration: (even without CARenderServer
 *   and on presentsWithTransaction = YES paths where apps call [drawable present]
 *   directly instead of [cmd presentDrawable:]).
 * - Logs nextDrawable starvation (nil return) unconditionally (rate-limited) and
 *   full nextDrawable / addPresentedHandler: lifecycle under IOSWINE_METAL_TRACE=1. */
@interface IOSwineMetalDrawableHooks : NSObject
- (void)_iw_present;
- (void)_iw_presentAtTime:(double)time;
- (void)_iw_presentAfterMinimumDuration:(double)duration;
- (void)_iw_addPresentedHandler:(IWDrawableHandler)block;
- (id)_iw_nextDrawable;
@end

@implementation IOSwineMetalDrawableHooks
- (void)_iw_present {
    __attribute__((objc_precise_lifetime)) id keep = self;
    if (iw_metal_trace()) {
        static const char *const k[] = {"drawable"};
        const uint64_t v[] = {(uint64_t)(uintptr_t)keep};
        iw_log_kv("trace-drawable-present", k, v, 1);
    }
    [(IOSwineMetalDrawableHooks *)keep _iw_present];
    iw_fire_drawable_presented(keep);
}
- (void)_iw_presentAtTime:(double)time {
    __attribute__((objc_precise_lifetime)) id keep = self;
    [(IOSwineMetalDrawableHooks *)keep _iw_presentAtTime:time];
    iw_fire_drawable_presented(keep);
}
- (void)_iw_presentAfterMinimumDuration:(double)duration {
    __attribute__((objc_precise_lifetime)) id keep = self;
    [(IOSwineMetalDrawableHooks *)keep _iw_presentAfterMinimumDuration:duration];
    iw_fire_drawable_presented(keep);
}
- (void)_iw_addPresentedHandler:(IWDrawableHandler)block {
    if (!block) return;
    bool trace = iw_metal_trace();
    NSUInteger st = [self respondsToSelector:@selector(status)] ? [(id<IWDrawableNotify>)self status] : 0;
    bool immediate = (st == 2);
    if (trace) {
        static const char *const k[] = {"drawable", "status", "immediate"};
        const uint64_t v[] = {(uint64_t)(uintptr_t)self, st, immediate ? 1u : 0u};
        iw_log_kv("trace-addPresentedHandler", k, v, 3);
    }
    if (immediate) {
        IWDrawableHandler copy = [block copy];
        copy(self);
        return;
    }
    [(IOSwineMetalDrawableHooks *)self _iw_addPresentedHandler:block];
}
- (id)_iw_nextDrawable {
    static uint64_t g_next_seq;
    static uint32_t g_nil_logged;
    uint64_t seq = __atomic_add_fetch(&g_next_seq, 1, __ATOMIC_RELAXED);
    bool trace = iw_metal_trace();
    if (trace) {
        static const char *const k[] = {"seq", "layer", "maxCount", "tx"};
        uint64_t maxC = [self respondsToSelector:@selector(maximumDrawableCount)]
                            ? [(id<IWLayerNotify>)self maximumDrawableCount] : 0;
        uint64_t tx = [self respondsToSelector:@selector(presentsWithTransaction)]
                          ? (uint64_t)[(id<IWLayerNotify>)self presentsWithTransaction] : 0;
        const uint64_t v[] = {seq, (uint64_t)(uintptr_t)self, maxC, tx};
        iw_log_kv("trace-nextDrawable-enter", k, v, 4);
    }
    id drawable = [(IOSwineMetalDrawableHooks *)self _iw_nextDrawable];
    if (!drawable) {
        uint32_t n = __atomic_fetch_add(&g_nil_logged, 1, __ATOMIC_RELAXED);
        if (trace || n < 8) {
            static const char *const k[] = {"seq", "layer", "maxCount", "tx"};
            uint64_t maxC = [self respondsToSelector:@selector(maximumDrawableCount)]
                                ? [(id<IWLayerNotify>)self maximumDrawableCount] : 0;
            uint64_t tx = [self respondsToSelector:@selector(presentsWithTransaction)]
                              ? (uint64_t)[(id<IWLayerNotify>)self presentsWithTransaction] : 0;
            const uint64_t v[] = {seq, (uint64_t)(uintptr_t)self, maxC, tx};
            iw_log_kv("nextDrawable-nil", k, v, 4);
        }
    } else if (trace) {
        id tex = [drawable respondsToSelector:@selector(texture)]
                     ? [(id<IWDrawableNotify>)drawable texture] : nil;
        uint64_t w = [tex isKindOfClass:[IOSwineMetalTexture class]] ? [(IOSwineMetalTexture *)tex width] : 0;
        uint64_t h = [tex isKindOfClass:[IOSwineMetalTexture class]] ? [(IOSwineMetalTexture *)tex height] : 0;
        static const char *const k[] = {"seq", "drawable", "w", "h"};
        const uint64_t v[] = {seq, (uint64_t)(uintptr_t)drawable, w, h};
        iw_log_kv("trace-nextDrawable-exit", k, v, 4);
    }
    return drawable;
}
@end

static void iw_swizzle_method(Class targetCls, SEL origSel, SEL swizSel,
                              void *(*getMethod)(Class, SEL),
                              void *(*getImp)(void *),
                              const char *(*getTypes)(void *),
                              bool (*addMethod)(Class, SEL, void *, const char *),
                              void (*exchange)(void *, void *)) {
    void *orig = getMethod(targetCls, origSel);
    void *hook = getMethod([IOSwineMetalDrawableHooks class], swizSel);
    if (!orig || !hook) return;
    void *imp = getImp(hook);
    const char *types = getTypes(hook);
    if (!imp || !types) return;
    if (!addMethod(targetCls, swizSel, imp, types)) return;
    void *added = getMethod(targetCls, swizSel);
    if (added) exchange(orig, added);
}

static void iw_install_drawable_hooks(void) {
    static bool g_drawable_hooked, g_layer_hooked;
    if (__atomic_load_n(&g_drawable_hooked, __ATOMIC_ACQUIRE) &&
        __atomic_load_n(&g_layer_hooked, __ATOMIC_ACQUIRE))
        return;
    @synchronized([IOSwineMetalDevice class]) {
        void *(*getMethod)(Class, SEL) = iw_dlsym_fn("class_getInstanceMethod");
        void *(*getImp)(void *) = iw_dlsym_fn("method_getImplementation");
        const char *(*getTypes)(void *) = iw_dlsym_fn("method_getTypeEncoding");
        bool (*addMethod)(Class, SEL, void *, const char *) = iw_dlsym_fn("class_addMethod");
        void (*exchange)(void *, void *) = iw_dlsym_fn("method_exchangeImplementations");
        if (!getMethod || !getImp || !getTypes || !addMethod || !exchange) return;
        if (!g_drawable_hooked) {
            Class drawableCls = objc_lookUpClass("CAMetalDrawable");
            if (drawableCls) {
                iw_swizzle_method(drawableCls, @selector(present), @selector(_iw_present),
                                  getMethod, getImp, getTypes, addMethod, exchange);
                iw_swizzle_method(drawableCls, @selector(presentAtTime:), @selector(_iw_presentAtTime:),
                                  getMethod, getImp, getTypes, addMethod, exchange);
                iw_swizzle_method(drawableCls, @selector(presentAfterMinimumDuration:),
                                  @selector(_iw_presentAfterMinimumDuration:),
                                  getMethod, getImp, getTypes, addMethod, exchange);
                iw_swizzle_method(drawableCls, @selector(addPresentedHandler:),
                                  @selector(_iw_addPresentedHandler:),
                                  getMethod, getImp, getTypes, addMethod, exchange);
                __atomic_store_n(&g_drawable_hooked, true, __ATOMIC_RELEASE);
            }
        }
        if (!g_layer_hooked) {
            Class layerCls = objc_lookUpClass("CAMetalLayer");
            if (layerCls) {
                iw_swizzle_method(layerCls, @selector(nextDrawable), @selector(_iw_nextDrawable),
                                  getMethod, getImp, getTypes, addMethod, exchange);
                __atomic_store_n(&g_layer_hooked, true, __ATOMIC_RELEASE);
            }
        }
    }
}
