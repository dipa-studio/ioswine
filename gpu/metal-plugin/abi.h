/* SDK-free arm64 declarations for the private 23G90 selectors; no superclass layout overlays. */
#pragma once
#include "pixels.h"

#define nil ((id)0)
typedef unsigned long NSUInteger;
typedef struct __IOSurface *IOSurfaceRef;
@class NSString, NSDictionary, NSError;
__attribute__((objc_root_class)) @interface NSObject { Class isa; }
+ (Class)class;
+ (instancetype)alloc;
+ (instancetype)new;
- (instancetype)init;
- (bool)isKindOfClass:(Class)cls;
- (bool)isEqual:(id)object;
- (bool)respondsToSelector:(SEL)selector;
- (NSString *)description;
- (id)copy;
@end
@interface NSString : NSObject
@property(readonly) const char *UTF8String;
+ (instancetype)stringWithUTF8String:(const char *)s;
- (NSUInteger)lengthOfBytesUsingEncoding:(NSUInteger)encoding;
@end
@interface NSData : NSObject
+ (instancetype)dataWithBytes:(const void *)bytes length:(NSUInteger)length;
+ (instancetype)dataWithContentsOfFile:(NSString *)path options:(NSUInteger)mask error:(NSError **)error;
@property(readonly) const void *bytes;
@property(readonly) NSUInteger length;
@end
@interface NSURL : NSObject
@property(readonly) NSString *path;
@end
@interface NSBundle : NSObject
+ (instancetype)mainBundle;
- (NSString *)pathForResource:(NSString *)name ofType:(NSString *)ext;
@end
extern const char *getenv(const char *);
extern size_t strlen(const char *);
extern int strcmp(const char *, const char *);
extern id dispatch_data_create_map(id data, const void **bytes, size_t *length)
    __attribute__((ns_returns_retained));
@interface NSDictionary : NSObject
+ (instancetype)dictionaryWithObjects:(const id [])objects forKeys:(const id [])keys count:(NSUInteger)n;
@end
@interface NSMutableDictionary : NSDictionary
@end
@interface NSError : NSObject
+ (instancetype)errorWithDomain:(NSString *)domain code:(long)code userInfo:(NSDictionary *)info;
@end
extern NSString *const NSLocalizedDescriptionKey;
@interface NSArray : NSObject
- (id)objectAtIndexedSubscript:(NSUInteger)index;
@property(readonly) NSUInteger count;
@end
@interface NSMutableArray : NSArray
- (void)addObject:(id)object;
- (bool)containsObject:(id)object;
@end
@interface NSCondition : NSObject
- (void)lock;
- (void)unlock;
- (void)wait;
- (void)broadcast;
@end
extern Protocol *objc_getProtocol(const char *name);
extern bool class_addProtocol(Class cls, Protocol *protocol);
extern bool class_conformsToProtocol(Class cls, Protocol *protocol);
extern void *calloc(size_t count, size_t size);
extern void free(void *p);

/* Sparse declaration of the 264-byte value returned by -[_MTLDevice limits].
 * Only named fields below are written by this backend's initLimits. */
typedef struct {
    uint32_t maxFramebufferStorageBits, beforeAttachments[7], maxColorAttachments;
    uint32_t beforeWidth[24], maxTextureWidth2D, maxTextureHeight2D;
    uint32_t beforeLayers[4], maxTextureLayers, linearTextureAlignmentBytes;
    uint32_t iosurfaceTextureAlignmentBytes, iosurfaceReadOnlyTextureAlignmentBytes;
    uint32_t remaining[21];
    uint64_t maxBufferLength;
} IWDeviceLimits;
_Static_assert(offsetof(IWDeviceLimits, maxTextureWidth2D) == 33 * 4 &&
               offsetof(IWDeviceLimits, maxBufferLength) == 256 && sizeof(IWDeviceLimits) == 264,
               "23G90 limits layout");
@interface _MTLDevice : NSObject
- (const IWDeviceLimits *)limits;
- (NSUInteger)minimumLinearTextureAlignmentForPixelFormat:(NSUInteger)format;
- (void)initFeatureQueries;
- (void)initWorkarounds;
@end
@interface _MTLObjectWithLabel : NSObject
@property(copy) NSString *label;
@end
@interface NSDictionary (IWEnumeration)
@property(readonly) NSUInteger count;
@property(readonly) NSArray *allKeys;
- (id)objectForKey:(id)key;
@end
@interface MTLCompileOptions : NSObject
@property(readonly) NSDictionary *preprocessorMacros;
@property(readonly) bool fastMathEnabled;
@property(readonly) NSUInteger languageVersion, libraryType, optimizationLevel, compileSymbolVisibility;
@property(readonly) NSArray *libraries;
@property(readonly) NSString *installName;
@property(readonly) bool preserveInvariance;
@end
@interface MTLStencilDescriptor : NSObject
@property(readonly) NSUInteger stencilCompareFunction, stencilFailureOperation, depthFailureOperation;
@property(readonly) NSUInteger depthStencilPassOperation;
@property(readonly) uint32_t readMask, writeMask;
@end
@interface MTLDepthStencilDescriptor : NSObject
@property(readonly) NSUInteger depthCompareFunction;
@property(readonly, getter=isDepthWriteEnabled) bool depthWriteEnabled;
@property(readonly) MTLStencilDescriptor *frontFaceStencil, *backFaceStencil;
@property(readonly) NSString *label;
@end
@interface MTLFunctionConstantValues : NSObject
@end
@interface MTLFunctionDescriptor : NSObject
@property(readonly) NSString *name, *specializedName;
@property(readonly) MTLFunctionConstantValues *constantValues;
@property(readonly) NSUInteger options;
@property(readonly) NSArray *binaryArchives;
@end
@interface MTLIntersectionFunctionDescriptor : MTLFunctionDescriptor
@end
typedef struct _NSRange { NSUInteger location, length; } IWRange;
typedef struct { NSUInteger size, align; } IWSizeAndAlign;
typedef struct { uint8_t red, green, blue, alpha; } IWTextureSwizzle;
struct MTLResourceID { uint64_t _impl; };
typedef void (^IWDeallocator)(void *pointer, NSUInteger length);
typedef void (^IWCommandHandler)(id commandBuffer);
typedef void (^IWFunctionCompletionHandler)(id function, NSError *error);
typedef void (^IWPipelineCompletionHandler)(id pipelineState, NSError *error);
typedef void (^IWPipelineReflectionCompletionHandler)(id pipelineState, id reflection, NSError *error);

@interface MTLTextureDescriptor : NSObject
@property(readonly) NSUInteger width, height, depth, textureType, pixelFormat;
@property(readonly) NSUInteger sampleCount, mipmapLevelCount, arrayLength, usage, storageMode, rotation;
@property(readonly) NSUInteger cpuCacheMode, hazardTrackingMode, resourceOptions;
@property(readonly) bool framebufferOnly;
@end
@interface MTLHeapDescriptor : NSObject
@property(readonly) NSUInteger size, storageMode, cpuCacheMode, hazardTrackingMode, type;
@end
@interface MTLComputePipelineDescriptor : NSObject
@property(readonly) id computeFunction;
@property(readonly) NSString *label;
@property(readonly) NSUInteger maxTotalThreadsPerThreadgroup;
@property(readonly) bool supportIndirectCommandBuffers;
@property(readonly) id stageInputDescriptor;
@end
@interface MTLTextureViewDescriptor : NSObject
@property(readonly) NSUInteger pixelFormat, textureType;
@property(readonly) IWRange levelRange, sliceRange;
@property(readonly) IWTextureSwizzle swizzle;
@end
@interface MTLCommandBufferDescriptor : NSObject
@property(readonly) bool retainedReferences;
@property(readonly) NSUInteger errorOptions;
@end
@interface MTLSamplerDescriptor : NSObject
@property(readonly) NSUInteger minFilter, magFilter, mipFilter, sAddressMode, tAddressMode, maxAnisotropy, compareFunction;
@property(readonly) bool normalizedCoordinates;
@property(readonly) float lodMinClamp, lodMaxClamp;
@end
@interface MTLRenderPassAttachmentDescriptor : NSObject
@property(readonly) id texture, resolveTexture;
@property(readonly) NSUInteger slice, level, depthPlane, loadAction, storeAction;
@property(readonly) NSUInteger resolveSlice, resolveLevel, resolveDepthPlane;
@end
@interface MTLRenderPassDepthAttachmentDescriptor : MTLRenderPassAttachmentDescriptor
@property(readonly) double clearDepth;
@end
@interface MTLRenderPassStencilAttachmentDescriptor : MTLRenderPassAttachmentDescriptor
@property(readonly) uint32_t clearStencil;
@end
@interface MTLRenderPassColorAttachmentDescriptor : MTLRenderPassAttachmentDescriptor
@property(readonly) IWColor clearColor;
@end
@interface MTLRenderPassColorAttachmentDescriptorArray : NSObject
- (MTLRenderPassColorAttachmentDescriptor *)objectAtIndexedSubscript:(NSUInteger)index;
@end
@interface MTLRenderPassDescriptor : NSObject
@property(readonly) MTLRenderPassColorAttachmentDescriptorArray *colorAttachments;
@property(readonly) MTLRenderPassDepthAttachmentDescriptor *depthAttachment;
@property(readonly) MTLRenderPassStencilAttachmentDescriptor *stencilAttachment;
@end
@interface MTLRenderPipelineColorAttachmentDescriptor : NSObject
@property(readonly) NSUInteger pixelFormat, writeMask;
@property(readonly, getter=isBlendingEnabled) bool blendingEnabled;
@property(readonly) NSUInteger sourceRGBBlendFactor, destinationRGBBlendFactor, rgbBlendOperation;
@property(readonly) NSUInteger sourceAlphaBlendFactor, destinationAlphaBlendFactor, alphaBlendOperation;
@end
@interface MTLRenderPipelineColorAttachmentDescriptorArray : NSObject
- (MTLRenderPipelineColorAttachmentDescriptor *)objectAtIndexedSubscript:(NSUInteger)i;
@end
@interface MTLVertexAttributeDescriptor : NSObject
@property(readonly) NSUInteger format, offset, bufferIndex;
@end
@interface MTLVertexBufferLayoutDescriptor : NSObject
@property(readonly) NSUInteger stride, stepFunction, stepRate;
@end
@interface MTLVertexAttributeDescriptorArray : NSObject
- (MTLVertexAttributeDescriptor *)objectAtIndexedSubscript:(NSUInteger)i;
@end
@interface MTLVertexBufferLayoutDescriptorArray : NSObject
- (MTLVertexBufferLayoutDescriptor *)objectAtIndexedSubscript:(NSUInteger)i;
@end
@interface MTLVertexDescriptor : NSObject
@property(readonly) MTLVertexAttributeDescriptorArray *attributes;
@property(readonly) MTLVertexBufferLayoutDescriptorArray *layouts;
@end
@interface MTLRenderPipelineDescriptor : NSObject
@property(readonly) MTLVertexDescriptor *vertexDescriptor;
@property(readonly) id vertexFunction, fragmentFunction;
@property(readonly,getter=isRasterizationEnabled) bool rasterizationEnabled;
@property(readonly,getter=isAlphaToCoverageEnabled) bool alphaToCoverageEnabled;
@property(readonly,getter=isAlphaToOneEnabled) bool alphaToOneEnabled;
@property(readonly) bool supportIndirectCommandBuffers;
@property(readonly) NSUInteger rasterSampleCount, depthAttachmentPixelFormat, stencilAttachmentPixelFormat;
@property(readonly) MTLRenderPipelineColorAttachmentDescriptorArray *colorAttachments;
@end
@protocol IWPresentable
- (void)present;
@property(readonly) id texture;
@end
@protocol IWEvent
- (void)setSignaledValue:(uint64_t)value;
@end


extern int IORegistryEntryGetRegistryEntryID(uint32_t port, uint64_t *result);
extern int IOObjectRetain(uint32_t port), IOObjectRelease(uint32_t port);
extern const void *CFRetain(const void *value);
extern void CFRelease(const void *value);
extern size_t IOSurfaceGetWidth(IOSurfaceRef), IOSurfaceGetHeight(IOSurfaceRef);
extern size_t IOSurfaceGetBytesPerRow(IOSurfaceRef), IOSurfaceGetAllocSize(IOSurfaceRef);
extern size_t IOSurfaceGetPlaneCount(IOSurfaceRef), IOSurfaceGetBytesPerElement(IOSurfaceRef);
extern size_t IOSurfaceGetOffsetOfPlane(IOSurfaceRef, size_t);
extern void *IOSurfaceGetBaseAddressOfPlane(IOSurfaceRef, size_t);
extern size_t IOSurfaceGetWidthOfPlane(IOSurfaceRef, size_t), IOSurfaceGetHeightOfPlane(IOSurfaceRef, size_t);
extern size_t IOSurfaceGetBytesPerRowOfPlane(IOSurfaceRef, size_t), IOSurfaceGetBytesPerElementOfPlane(IOSurfaceRef, size_t);
extern uint32_t IOSurfaceGetPixelFormat(IOSurfaceRef), IOSurfaceGetCompressionTypeOfPlane(IOSurfaceRef, size_t);
extern void *IOSurfaceGetBaseAddress(IOSurfaceRef);
extern uint32_t IOSurfaceGetSeed(IOSurfaceRef);
extern int IOSurfaceLock(IOSurfaceRef, uint32_t options, uint32_t *seed);
extern int IOSurfaceUnlock(IOSurfaceRef, uint32_t options, uint32_t *seed);
